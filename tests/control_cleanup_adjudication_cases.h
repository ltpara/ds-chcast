static_assert(!std::is_default_constructible_v<ControlCleanupAdjudicationGrant>);
static_assert(!std::is_copy_constructible_v<ControlCleanupAdjudicationGrant>);
static_assert(!std::is_default_constructible_v<ControlCleanupAdjudicationClaim>);
static_assert(!std::is_copy_constructible_v<ControlCleanupAdjudicationClaim>);
void control_role_receipt_canonical_encoding() {
    ControlRoleReceiptSnapshot receipt;
    receipt.version = 1; receipt.subject = "alice"; receipt.revision = std::string(64, 'a');
    receipt.policy_serial = 7; receipt.runtime_id = std::string(32, 'b'); receipt.sequence = 11;
    receipt.source_head = std::string(64, 'c'); receipt.state = "cleanup_pending";
    receipt.resources.push_back({std::string(32, 'd'), std::string(64, 'a'), 7, 65, 8,
        "pending", std::string(64, 'e')});
    std::string canonical, digest, error;
    const std::string expected = "{\"version\":1,\"subject\":\"alice\",\"revision\":\"" +
        std::string(64, 'a') + "\",\"policy_serial\":7,\"runtime_id\":\"" +
        std::string(32, 'b') + "\",\"sequence\":11,\"source_head\":\"" +
        std::string(64, 'c') + "\",\"state\":\"cleanup_pending\",\"resources\":[{\"session\":\"" +
        std::string(32, 'd') + "\",\"revision\":\"" + std::string(64, 'a') +
        "\",\"policy_serial\":7,\"id\":65,\"kind\":8,\"state\":\"pending\",\"evidence_digest\":\"" +
        std::string(64, 'e') + "\"}]}";
    check(encode_control_role_receipt(receipt, &canonical, &digest, &error) && canonical == expected &&
        digest.size() == 64, "native control receipt matches the canonical device-agent JSON format");

    auto invalid = receipt;
    invalid.resources[0].state = "verified";
    check(!encode_control_role_receipt(invalid, &canonical, &digest, &error),
        "native receipt cannot claim cleanup-pending when all resources are verified");

    auto escaped = receipt;
    escaped.subject = "alice<&>";
    check(encode_control_role_receipt(escaped, &canonical, &digest, &error) &&
        canonical.find("alice\\u003c\\u0026\\u003e") != std::string::npos,
        "native control receipt uses Go JSON's HTML-safe string encoding");

    auto invalid_utf8 = receipt;
    invalid_utf8.subject = std::string("alice\xff", 6);
    check(!encode_control_role_receipt(invalid_utf8, &canonical, &digest, &error),
        "native control receipt rejects invalid UTF-8 instead of signing a replacement");
}

void control_role_receipt_acknowledgement_golden() {
    static constexpr char fixture_hex[] =
        "4352413108006465766963652d313246c5c6d4f5dd4ac45df784dc210c66b114da5f3a56c0580a54ea7b24b6e52405"
        "00616c696365aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa0700000000000000"
        "62626262626262626262626262626262626262626262626262626262626262620b00000000000000"
        "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc02"
        "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd7b5514049b01000001"
        "5593562021c1566532ced4c3fce43a9e3271f15a1a372edc62645284cbeb1b48ffb1437a58c013b4cf08374079e118a0328302bf05a0868fb0cd4816711acd04";
    const auto nibble = [](char c) -> uint8_t {
        return static_cast<uint8_t>(c <= '9' ? c - '0' : c - 'a' + 10);
    };
    std::vector<uint8_t> fixture;
    fixture.reserve(sizeof(fixture_hex) / 2);
    for (size_t i = 0; i + 1 < sizeof(fixture_hex); i += 2)
        fixture.push_back(static_cast<uint8_t>((nibble(fixture_hex[i]) << 4) | nibble(fixture_hex[i + 1])));
    ControlRoleReceiptAcknowledgement ack;
    std::string error;
    const bool decoded = decode_control_role_receipt_acknowledgement(
        fixture, "device-1", "control-receipt-ack-fixture", &ack, &error);
    if (!decoded) std::printf("CRA1 golden decode failed: bytes=%zu error=%s\n", fixture.size(), error.c_str());
    check(decoded && ack.device_id == "device-1" && ack.subject == "alice" &&
        ack.revision == std::string(64, 'a') && ack.policy_serial == 7 &&
        ack.runtime_id == std::string(32, 'b') && ack.sequence == 11 &&
        ack.source_head == std::string(64, 'c') && ack.state == "cleanup_pending" &&
        ack.digest == std::string(64, 'd') && ack.reported_at_ms == 1765300000123ull && ack.current,
        "native CRA1 decoder accepts the deterministic Go-signed golden fixture");
    std::vector<uint8_t> reencoded;
    check(decoded && control_role_receipt_acknowledgement_bytes(ack, &reencoded, &error) && reencoded == fixture,
        "native CRA1 serializer preserves the exact Go binary handoff bytes");
    auto tampered = fixture;
    tampered.back() ^= 0x80;
    check(!decode_control_role_receipt_acknowledgement(
            tampered, "device-1", "control-receipt-ack-fixture", &ack, &error),
        "native CRA1 verifier rejects a modified signature");
    check(!decode_control_role_receipt_acknowledgement(
            fixture, "device-2", "control-receipt-ack-fixture", &ack, &error),
        "native CRA1 verifier rejects an acknowledgment for another device");
    check(!decode_control_role_receipt_acknowledgement(
            fixture, "device-1", "different-current-device-secret", &ack, &error),
        "native CRA1 verifier rejects a valid signature from a stale device key");
    auto trailing = fixture;
    trailing.push_back(0);
    check(!decode_control_role_receipt_acknowledgement(
            trailing, "device-1", "control-receipt-ack-fixture", &ack, &error),
        "native CRA1 parser rejects trailing bytes");
}

void adjudication_number(Bytes& output, uint64_t value, unsigned width = 8) {
    for (unsigned index = 0; index < width; ++index) output.push_back(static_cast<uint8_t>(value >> (8 * index)));
}
void adjudication_text(Bytes& output, const std::string& value) {
    adjudication_number(output, value.size(), 4); output.insert(output.end(), value.begin(), value.end());
}
void adjudication_hash(Bytes& output, const Bytes& value) {
    std::array<uint8_t, 32> digest{}; SHA256(value.data(), value.size(), digest.data());
    output.insert(output.end(), digest.begin(), digest.end());
}
Bytes adjudication_exit_observation(const ControlCleanupProducerExit& exit) {
    Bytes evidence = exit.evidence(); if (evidence.size() > 45) evidence.resize(45); return evidence;
}
Bytes adjudication_logical_preparation(const ControlCleanupResourceHistory& source, uint64_t participant,
    uint8_t role, const char* magic) {
    Bytes source_key{'C','P','R','1'};
    adjudication_text(source_key, source.context().session_id); adjudication_number(source_key, source.resource_id());
    adjudication_number(source_key, role); adjudication_number(source_key, static_cast<uint8_t>(source.resource().kind), 1);
    adjudication_number(source_key, source.resource().prepared.size(), 4);
    source_key.insert(source_key.end(), source.resource().prepared.begin(), source.resource().prepared.end());
    adjudication_number(source_key, source.records().size(), 4);
    for (const auto& record : source.records()) {
        adjudication_number(source_key, record.sequence); adjudication_number(source_key, record.effect_sequence);
        adjudication_number(source_key, static_cast<uint8_t>(record.kind), 1); adjudication_hash(source_key, record.data);
    }
    Bytes preparation{static_cast<uint8_t>(magic[0]), static_cast<uint8_t>(magic[1]),
        static_cast<uint8_t>(magic[2]), static_cast<uint8_t>(magic[3])};
    adjudication_number(preparation, participant); adjudication_text(preparation, source.context().session_id);
    adjudication_number(preparation, source.resource_id()); adjudication_number(preparation, role);
    adjudication_hash(preparation, source_key); return preparation;
}
Bytes adjudication_invalid_exit_terminal(const ControlCleanupAdjudicationRequest& request,
    const ControlCleanupSession& original, const ControlCleanupResource& source, uint8_t role, std::string* error) {
    Bytes evidence;
    if (role == 3) {
        const auto receive = ControlCleanupReceiveHistory::read(request.journal, original.context.session_id,
            source.id, 0, error);
        if (!receive) return {};
        for (const auto& exit : request.producers->exits()) if (exit && exit->original() == receive->context())
            evidence = adjudication_exit_observation(*exit);
        if (evidence.size() != 45) return {};
        evidence[4] = 2;
        Bytes terminal{'C','T','R','E','5'}; adjudication_number(terminal, source.id);
        adjudication_text(terminal, receive->context().session_id);
        adjudication_number(terminal, receive->context().process_id, 4); adjudication_number(terminal, receive->context().process_created);
        adjudication_number(terminal, evidence.size(), 4); terminal.insert(terminal.end(), evidence.begin(), evidence.end());
        adjudication_hash(terminal, receive->evidence()); return terminal;
    }
    const auto barrier = ControlCleanupBarrierHistory::read(request.producers->lineage()->source(),
        original.context.session_id, source.id, error);
    if (!barrier) return {};
    for (const auto& exit : request.producers->exits()) if (exit && exit->original() == original.context)
        evidence = adjudication_exit_observation(*exit);
    if (evidence.size() != 45) return {};
    evidence[4] = 2;
    Bytes terminal{'C','T','E','5'}; adjudication_number(terminal, source.id);
    adjudication_hash(terminal, barrier->evidence()); adjudication_hash(terminal, barrier->terminal());
    adjudication_number(terminal, 1, 4); adjudication_text(terminal, original.context.session_id);
    adjudication_number(terminal, evidence.size(), 4); terminal.insert(terminal.end(), evidence.begin(), evidence.end());
    return terminal;
}
bool produce_adjudication_verified_receiver(const std::filesystem::path& base) {
    chast_test_receive::Fixture f({}, base / "producer");
    auto receiver = f.receive(payload, 77, {}, {}, {}, true, true);
    FileReceiveCheckpoint checkpoint; std::string error, final;
    if (!receiver || !receiver->receiver || !receiver->receiver->checkpoint(checkpoint, &error) ||
        !receiver->receiver->write(reinterpret_cast<const uint8_t*>(payload.data()), payload.size(), &error) ||
        !receiver->receiver->finish(final, &error)) return false;
    f.life->publication_closed = false; f.stop();
    if (!chast_test_receive::wait_original([&] { return receiver->journal->verified(); })) return false;
    ExitProcess(0);
}
bool produce_adjudication_open_final_receiver(const std::filesystem::path& base) {
    chast_test_receive::Fixture f({}, base / "producer");
    auto receiver = f.receive(payload, 77, {}, {}, {}, true, true);
    FileReceiveCheckpoint checkpoint; std::string error, final;
    if (!receiver || !receiver->receiver || !receiver->receiver->checkpoint(checkpoint, &error) ||
        !receiver->receiver->write(reinterpret_cast<const uint8_t*>(payload.data()), payload.size(), &error) ||
        !receiver->receiver->finish(final, &error)) return false;
    ExitProcess(0);
}
bool produce_adjudication_cancelled_receiver(const std::filesystem::path& base) {
    chast_test_receive::Fixture f({}, base / "producer");
    auto receiver = f.receive(payload, 76, {}, {}, {}, true, true);
    FileReceiveCheckpoint checkpoint; std::string error;
    const size_t prefix = payload.size() / 2;
    if (!receiver || !receiver->receiver || !receiver->receiver->checkpoint(checkpoint, &error) ||
        !receiver->receiver->write(reinterpret_cast<const uint8_t*>(payload.data()), prefix, &error)) {
        std::printf("cancelled receiver setup: %s\n", error.c_str()); return false;
    }
    (void)receiver->receiver->abort(false, &error);
    receiver->journal->close_admission();
    if (!chast_test_receive::wait_original([&] { return receiver->journal->poll(&error); })) {
        std::printf("cancelled receiver terminal: %s\n", error.c_str()); return false;
    }
    ExitProcess(0);
}
bool produce_adjudication_cancelled_receiver_before_terminal(const std::filesystem::path& base) {
    chast_test_receive::Fixture f({}, base / "producer");
    auto receiver = f.receive(payload, 75, {}, {}, {}, true, true);
    FileReceiveCheckpoint checkpoint; std::string error;
    const size_t prefix = payload.size() / 2;
    if (!receiver || !receiver->receiver || !receiver->receiver->checkpoint(checkpoint, &error) ||
        !receiver->receiver->write(reinterpret_cast<const uint8_t*>(payload.data()), prefix, &error)) {
        std::printf("unconfirmed cancellation setup: %s\n", error.c_str()); return false;
    }
    (void)receiver->receiver->abort(false, &error);
    ExitProcess(0);
}
int produce_adjudication_multiple_final_receivers(const std::filesystem::path& base) {
    chast_test_receive::Fixture f({}, base / "producer");
    const auto first_payload = payload;
    const std::string second_payload = "second transfer in a later staging generation";
    auto first = f.receive(first_payload, 77, {}, {}, {}, true, true);
    FileReceiveCheckpoint first_checkpoint; std::string error, first_final;
    if (!first || !first->receiver || !first->receiver->checkpoint(first_checkpoint, &error) ||
        !first->receiver->write(reinterpret_cast<const uint8_t*>(first_payload.data()), first_payload.size(), &error) ||
        !first->receiver->finish(first_final, &error)) { std::printf("multi receiver first finish: %s\n", error.c_str()); return 10; }
    first->journal->close_admission();
    if (!chast_test_receive::wait_original([&] { return first->journal->poll(&error); })) {
        std::printf("multi receiver first terminal: %s\n", error.c_str()); return 12;
    }
    f.generation = generate_control_cleanup_id();
    auto second = f.receive(second_payload, 78, {}, {}, {}, true, true);
    FileReceiveCheckpoint second_checkpoint; std::string second_final;
    if (!second || !second->receiver || !second->receiver->checkpoint(second_checkpoint, &error) ||
        !second->receiver->write(reinterpret_cast<const uint8_t*>(second_payload.data()), second_payload.size(), &error) ||
        !second->receiver->finish(second_final, &error)) { std::printf("multi receiver second finish: %s\n", error.c_str()); return 13; }
    ExitProcess(0);
}
bool produce_clean_adjudication_lineage(const std::filesystem::path& base) {
    const auto root = base / "producer" / "journal";
    std::error_code ec; std::filesystem::create_directories(root.parent_path(), ec);
    if (ec) return false;
    ControlCleanupContext original;
    std::string error;
    if (!capture_control_cleanup_process(original, &error)) return false;
    original.store.host_id = "observed-receiver-fixture";
    original.store.host_fingerprint = std::string(64, 'a');
    original.runtime_id = std::string(32, '1'); original.session_id = std::string(32, '2');
    original.connection_id = 129; original.subject = "alice"; original.revision.fill(9); original.policy_serial = 17;
    if (!harden_machine_state_directory(root.wstring(), &error)) return false;
    auto journal = ControlCleanupJournal::open(root.wstring(), original.store, &error);
    if (!journal || !journal->begin(original, &error) ||
        !journal->prepare(original.session_id, 1, ControlCleanupResourceKind::Media, {'C','L','N','1'}, &error) ||
        !journal->retire(original.session_id, 1, &error) || !journal->verify(original.session_id, 1, {'C','L','E','1'}, &error) ||
        !journal->end(original.session_id, &error)) return false;
    journal.reset();
    ExitProcess(0);
    return true;
}
bool produce_unended_verified_adjudication_lineage(const std::filesystem::path& base) {
    const auto root = base / "producer" / "journal";
    std::error_code ec; std::filesystem::create_directories(root.parent_path(), ec);
    if (ec) return false;
    ControlCleanupContext original;
    std::string error;
    if (!capture_control_cleanup_process(original, &error)) return false;
    original.store.host_id = "observed-receiver-fixture";
    original.store.host_fingerprint = std::string(64, 'a');
    original.runtime_id = std::string(32, '1'); original.session_id = std::string(32, '2');
    original.connection_id = 130; original.subject = "alice"; original.revision.fill(9); original.policy_serial = 17;
    if (!harden_machine_state_directory(root.wstring(), &error)) return false;
    auto journal = ControlCleanupJournal::open(root.wstring(), original.store, &error);
    const auto kind = ControlCleanupResourceKind::Media;
    if (!journal || !journal->begin(original, &error) ||
        !journal->prepare(original.session_id, 1, kind, {'C','S','P','1',static_cast<uint8_t>(kind)}, &error) ||
        !journal->retire(original.session_id, 1, &error) ||
        !journal->verify(original.session_id, 1, {'C','L','E','1'}, &error)) return false;
    journal.reset();
    ExitProcess(0);
}
bool produce_never_submitted_adjudication_lineage(const std::filesystem::path& base, int unknown_effect) {
    const auto root = base / "producer" / "journal";
    std::error_code ec; std::filesystem::create_directories(root.parent_path(), ec);
    if (ec) { std::printf("never-submitted producer directories: %s\n", ec.message().c_str()); return false; }
    ControlCleanupContext original; std::string error;
    if (!capture_control_cleanup_process(original, &error)) return false;
    original.store.host_id = "observed-receiver-fixture"; original.store.host_fingerprint = std::string(64, 'a');
    original.runtime_id = std::string(32, '1'); original.session_id = std::string(32, '2');
    original.connection_id = 131; original.subject = "alice"; original.revision.fill(9); original.policy_serial = 17;
    if (!harden_machine_state_directory(root.wstring(), &error)) {
        std::printf("never-submitted producer hardening: %s\n", error.c_str()); return false;
    }
    auto journal = ControlCleanupJournal::open(root.wstring(), original.store, &error);
    ControlCleanupContext cross_session_baseline = original;
    cross_session_baseline.session_id = std::string(32, '3'); cross_session_baseline.connection_id = 132;
    if (unknown_effect == 16) {
        Bytes baseline_preparation{'C','W','L','1'};
        adjudication_number(baseline_preparation, 28);
        baseline_preparation.insert(baseline_preparation.end(), 32, 'c');
        adjudication_number(baseline_preparation, cross_session_baseline.process_id, 4);
        adjudication_number(baseline_preparation, cross_session_baseline.os_session_id, 4);
        adjudication_number(baseline_preparation, cross_session_baseline.process_created);
        const auto append_baseline_field = [&](const std::string& value) {
            adjudication_number(baseline_preparation, value.size(), 2);
            baseline_preparation.insert(baseline_preparation.end(), value.begin(), value.end());
        };
        append_baseline_field(cross_session_baseline.store.owner_sid);
        append_baseline_field("WinSta0"); append_baseline_field("Default");
        if (!journal || !journal->begin(cross_session_baseline, &error) ||
            !journal->prepare_with_cleanup(cross_session_baseline.session_id, 204,
                ControlCleanupResourceKind::Wallpaper, baseline_preparation, 64, &error)) {
            std::printf("cross-session wallpaper baseline setup: %s\n", error.c_str()); return false;
        }
    }
    constexpr uint64_t transport = 1, input_placeholder = 2, input_observed = 3;
    const auto input = ControlCleanupResourceKind::Input;
    if (!journal || !journal->begin(original, &error) ||
        !journal->prepare(original.session_id, transport, ControlCleanupResourceKind::Transport, {'C','T','S','1'}, &error) ||
        !journal->prepare(original.session_id, input_placeholder, input, {'C','I','P','1'}, &error) ||
        !journal->prepare_with_cleanup(original.session_id, input_observed, input, {'C','I','P','2'}, 3, &error)) {
        std::printf("never-submitted producer setup: %s\n", error.c_str()); return false;
    }
    // Exercise every application-resource kind accepted by the zero-effect
    // exit participant. These are deliberately placeholders: they prove only
    // that no native effect was submitted for that resource.
    for (uint8_t raw = static_cast<uint8_t>(ControlCleanupResourceKind::BlockInput);
         raw <= static_cast<uint8_t>(ControlCleanupResourceKind::Power); ++raw) {
        const auto kind = static_cast<ControlCleanupResourceKind>(raw);
        if (kind == ControlCleanupResourceKind::Transport) continue;
        const uint64_t resource = 100 + raw;
        if (!journal->prepare(original.session_id, resource, kind,
                {'C','S','P','1',raw}, &error)) {
            std::printf("never-submitted application setup: %s\n", error.c_str()); return false;
        }
    }
    const auto prepare_actual = [&](uint64_t id, ControlCleanupResourceKind kind, const Bytes& data) {
        return unknown_effect >= 7 ? journal->prepare_with_cleanup(original.session_id, id, kind, data, 64, &error) :
            journal->prepare(original.session_id, id, kind, data, &error);
    };
    if (unknown_effect == 7 || unknown_effect == 9 || unknown_effect == 10 ||
        unknown_effect == 12 || unknown_effect == 13 || unknown_effect == 14 || unknown_effect == 15 ||
        unknown_effect == 16 || unknown_effect == 17 || unknown_effect == 18 || unknown_effect == 19 ||
        unknown_effect == 20 || unknown_effect == 21) {
        for (const auto kind : {ControlCleanupResourceKind::BlockInput, ControlCleanupResourceKind::Wallpaper,
                ControlCleanupResourceKind::Power}) {
            const auto raw = static_cast<uint8_t>(kind); const auto parent = 16 + raw;
            if (!journal->prepare(original.session_id, parent, kind, {'C','S','P','1',raw}, &error) ||
                !journal->effect_intent(original.session_id, parent, 1, {'C','S','I','1',raw}, &error)) {
                std::printf("application scope setup: %s\n", error.c_str()); return false;
            }
        }
    }
    if (unknown_effect == 11) {
        if (!journal->prepare(original.session_id, 4, ControlCleanupResourceKind::BlockInput,
                {'C','S','P','1',static_cast<uint8_t>(ControlCleanupResourceKind::BlockInput)}, &error)) {
            std::printf("low-id application child setup: %s\n", error.c_str()); return false;
        }
        for (uint8_t raw = static_cast<uint8_t>(ControlCleanupResourceKind::BlockInput);
             raw <= static_cast<uint8_t>(ControlCleanupResourceKind::Power); ++raw) {
            const auto kind = static_cast<ControlCleanupResourceKind>(raw);
            if (kind == ControlCleanupResourceKind::Transport) continue;
            const uint64_t parent = 16 + raw;
            if (!journal->prepare(original.session_id, parent, kind, {'C','S','P','1',raw}, &error) ||
                !journal->effect_intent(original.session_id, parent, 1, {'C','S','I','1',raw}, &error)) {
                std::printf("empty application scope setup: %s\n", error.c_str()); return false;
            }
        }
    }
    if (unknown_effect >= 3 && unknown_effect != 11) {
        Bytes unused_power{'C','P','L','1'};
        adjudication_number(unused_power, 16 + static_cast<uint8_t>(ControlCleanupResourceKind::Power));
        unused_power.insert(unused_power.end(), 32, 'a');
        adjudication_number(unused_power, 1, 1);
        adjudication_number(unused_power, sizeof(void*), 1);
        if (!prepare_actual(200, ControlCleanupResourceKind::Power, unused_power)) {
            std::printf("never-submitted power setup: %s\n", error.c_str()); return false;
        }
        if (unknown_effect == 3) {
            auto malformed_power = unused_power;
            malformed_power[12] = 'A'; // CPL1 object IDs are canonical lowercase hex.
            if (!prepare_actual(201, ControlCleanupResourceKind::Power, malformed_power)) {
                std::printf("malformed power setup: %s\n", error.c_str()); return false;
            }
        }
        Bytes unused_block_input{'C','B','L','1'};
        adjudication_number(unused_block_input, 18);
        unused_block_input.insert(unused_block_input.end(), 32, 'b');
        adjudication_number(unused_block_input, 1234, 4);
        adjudication_number(unused_block_input, 777);
        const auto append_name = [&](const std::string& value) {
            const size_t length = value.size();
            adjudication_number(unused_block_input, length, 2);
            unused_block_input.insert(unused_block_input.end(), value.begin(), value.end());
        };
        append_name("WinSta0"); append_name("Default");
        if (!prepare_actual(202, ControlCleanupResourceKind::BlockInput, unused_block_input)) {
            std::printf("never-submitted block input setup: %s\n", error.c_str()); return false;
        }
        if (unknown_effect == 4) {
            auto malformed_block_input = unused_block_input;
            malformed_block_input[12] = 'B'; // CBL1 object IDs are canonical lowercase hex.
            if (!prepare_actual(203, ControlCleanupResourceKind::BlockInput, malformed_block_input)) {
                std::printf("malformed block input setup: %s\n", error.c_str()); return false;
            }
        }
        Bytes unused_wallpaper{'C','W','L','1'};
        adjudication_number(unused_wallpaper, 28);
        unused_wallpaper.insert(unused_wallpaper.end(), 32, 'c');
        adjudication_number(unused_wallpaper, original.process_id, 4);
        adjudication_number(unused_wallpaper, original.os_session_id, 4);
        adjudication_number(unused_wallpaper, original.process_created);
        const auto append_wallpaper_field = [&](const std::string& value) {
            adjudication_number(unused_wallpaper, value.size(), 2);
            unused_wallpaper.insert(unused_wallpaper.end(), value.begin(), value.end());
        };
        append_wallpaper_field(original.store.owner_sid);
        append_wallpaper_field("WinSta0"); append_wallpaper_field("Default");
        if (!prepare_actual(204, ControlCleanupResourceKind::Wallpaper, unused_wallpaper)) {
            std::printf("never-submitted wallpaper setup: %s\n", error.c_str()); return false;
        }
        Bytes unused_wallpaper_lease{'C','W','S','1'};
        adjudication_number(unused_wallpaper_lease, 28);
        const auto append_lease_field = [&](const std::string& value) {
            adjudication_number(unused_wallpaper_lease, value.size(), 2);
            unused_wallpaper_lease.insert(unused_wallpaper_lease.end(), value.begin(), value.end());
        };
        append_lease_field(std::string(32, 'd')); append_lease_field(std::string(32, 'c'));
        adjudication_number(unused_wallpaper_lease, 204);
        const auto& lease_baseline_context = unknown_effect == 16 ? cross_session_baseline : original;
        append_lease_field(lease_baseline_context.store.host_id); append_lease_field(lease_baseline_context.store.host_fingerprint);
        append_lease_field(lease_baseline_context.store.owner_sid); append_lease_field(lease_baseline_context.runtime_id);
        append_lease_field(lease_baseline_context.session_id); adjudication_number(unused_wallpaper_lease, lease_baseline_context.connection_id);
        append_lease_field(lease_baseline_context.subject);
        unused_wallpaper_lease.insert(unused_wallpaper_lease.end(), lease_baseline_context.revision.begin(), lease_baseline_context.revision.end());
        adjudication_number(unused_wallpaper_lease, lease_baseline_context.policy_serial);
        adjudication_number(unused_wallpaper_lease, lease_baseline_context.os_session_id, 4);
        adjudication_number(unused_wallpaper_lease, lease_baseline_context.process_id, 4);
        adjudication_number(unused_wallpaper_lease, lease_baseline_context.process_created);
        if (!prepare_actual(206, ControlCleanupResourceKind::Wallpaper, unused_wallpaper_lease)) {
            std::printf("never-submitted wallpaper lease setup: %s\n", error.c_str()); return false;
        }
        if ((unknown_effect == 9 || unknown_effect == 16) && !journal->retire(original.session_id, 206, &error)) {
            std::printf("never-acquired wallpaper lease retirement: %s\n", error.c_str()); return false;
        }
        if (unknown_effect == 16) {
            ControlCleanupContext shared_lease_owner = original;
            shared_lease_owner.session_id = std::string(32, '4'); shared_lease_owner.connection_id = 133;
            Bytes shared_lease{'C','W','S','1'};
            adjudication_number(shared_lease, 28);
            const auto append_shared_lease_field = [&](const std::string& value) {
                adjudication_number(shared_lease, value.size(), 2);
                shared_lease.insert(shared_lease.end(), value.begin(), value.end());
            };
            append_shared_lease_field(std::string(32, 'e')); append_shared_lease_field(std::string(32, 'c'));
            adjudication_number(shared_lease, 204);
            append_shared_lease_field(cross_session_baseline.store.host_id);
            append_shared_lease_field(cross_session_baseline.store.host_fingerprint);
            append_shared_lease_field(cross_session_baseline.store.owner_sid);
            append_shared_lease_field(cross_session_baseline.runtime_id);
            append_shared_lease_field(cross_session_baseline.session_id);
            adjudication_number(shared_lease, cross_session_baseline.connection_id);
            append_shared_lease_field(cross_session_baseline.subject);
            shared_lease.insert(shared_lease.end(), cross_session_baseline.revision.begin(), cross_session_baseline.revision.end());
            adjudication_number(shared_lease, cross_session_baseline.policy_serial);
            adjudication_number(shared_lease, cross_session_baseline.os_session_id, 4);
            adjudication_number(shared_lease, cross_session_baseline.process_id, 4);
            adjudication_number(shared_lease, cross_session_baseline.process_created);
            if (!journal->begin(shared_lease_owner, &error) ||
                !journal->prepare(shared_lease_owner.session_id, 207, ControlCleanupResourceKind::Wallpaper,
                    shared_lease, &error)) {
                std::printf("second shared-baseline lease setup: %s\n", error.c_str()); return false;
            }
        }
        if (unknown_effect == 5) {
            auto malformed_wallpaper = unused_wallpaper;
            malformed_wallpaper[12] = 'C'; // CWL1 object IDs are canonical lowercase hex.
            if (!prepare_actual(205, ControlCleanupResourceKind::Wallpaper, malformed_wallpaper)) {
                std::printf("malformed wallpaper setup: %s\n", error.c_str()); return false;
            }
        }
        if (unknown_effect == 6) {
            auto malformed_wallpaper_lease = unused_wallpaper_lease;
            malformed_wallpaper_lease[48] = 'D'; // CWS1 baseline object IDs are canonical lowercase hex.
            if (!prepare_actual(207, ControlCleanupResourceKind::Wallpaper, malformed_wallpaper_lease) ||
                !journal->retire(original.session_id, 207, &error)) {
                std::printf("malformed wallpaper lease setup: %s\n", error.c_str()); return false;
            }
        }
    }
    // A syntactically valid placeholder must not hide a committed native
    // effect. The successor test checks that this source stays unresolved.
    if (unknown_effect == 1 && !journal->effect_intent(original.session_id, input_observed, 1, {'C','I','N','1'}, &error)) {
        std::printf("unknown native effect setup: %s\n", error.c_str()); return false;
    }
    if (unknown_effect == 2) {
        for (uint8_t raw = static_cast<uint8_t>(ControlCleanupResourceKind::BlockInput);
             raw <= static_cast<uint8_t>(ControlCleanupResourceKind::Power); ++raw) {
            if (raw == static_cast<uint8_t>(ControlCleanupResourceKind::Transport)) continue;
            if (!journal->effect_intent(original.session_id, 100 + raw, 1, {'C','E','F',raw}, &error)) {
                std::printf("unknown application native effect setup: %s\n", error.c_str()); return false;
            }
        }
    }
    if (unknown_effect == 3 && !journal->effect_intent(original.session_id, 200, 1, {'C','P','I','1'}, &error)) {
        std::printf("unknown power request effect setup: %s\n", error.c_str()); return false;
    }
    if (unknown_effect == 4 && !journal->effect_intent(original.session_id, 202, 1, {'C','B','I','1'}, &error)) {
        std::printf("unknown block input effect setup: %s\n", error.c_str()); return false;
    }
    if (unknown_effect == 5 && !journal->effect_intent(original.session_id, 204, 1, {'C','W','I','1'}, &error)) {
        std::printf("unknown wallpaper effect setup: %s\n", error.c_str()); return false;
    }
    if (unknown_effect == 6 && !journal->effect_intent(original.session_id, 206, 1, {'C','W','A','1'}, &error)) {
        std::printf("unknown wallpaper lease effect setup: %s\n", error.c_str()); return false;
    }
    if (unknown_effect >= 7 && unknown_effect != 11) {
        PowerRequestIntent power_create; power_create.object_id = std::string(32, 'a'); power_create.sequence = 1;
        power_create.api = PowerRequestApi::Create; power_create.requirement = PowerRequestRequirement::None;
        power_create.context_version = POWER_REQUEST_CONTEXT_VERSION; power_create.context_flags = POWER_REQUEST_CONTEXT_SIMPLE_STRING;
        power_create.reason = "chast: an authenticated remote session is active [" + power_create.object_id + "]";
        Bytes power_create_intent;
        if (!encode_control_cleanup_power_intent(power_create, power_create_intent, &error) ||
            !journal->retire(original.session_id, 200, &error) ||
            !journal->effect_not_submitted(original.session_id, 200, 1, power_create_intent, &error)) {
            std::printf("power NotSubmitted setup: %s\n", error.c_str()); return false;
        }

        BlockInputIntent block_enable; block_enable.object_id = std::string(32, 'b');
        block_enable.thread = {1234, 777, "WinSta0", "Default"}; block_enable.sequence = 1; block_enable.block = true;
        Bytes block_enable_intent;
        if (!encode_control_cleanup_block_input_intent(block_enable, block_enable_intent, &error) ||
            !journal->effect_intent(original.session_id, 202, 1, block_enable_intent, &error) ||
            !journal->retire(original.session_id, 202, &error) ||
            !journal->effect_not_submitted(original.session_id, 202, 1, block_enable_intent, &error)) {
            std::printf("BlockInput NotSubmitted setup: %s\n", error.c_str()); return false;
        }

        WallpaperDesktopContext wallpaper_desktop{original.process_id, original.os_session_id,
            original.process_created, original.store.owner_sid, "WinSta0", "Default"};
        WallpaperIntent wallpaper_capture{std::string(32, 'c'), wallpaper_desktop, 1, WallpaperApi::Capture, {}, false};
        Bytes wallpaper_capture_intent;
        if (!encode_control_cleanup_wallpaper_intent(wallpaper_capture, wallpaper_capture_intent, &error) ||
            !journal->effect_intent(original.session_id, 204, 1, wallpaper_capture_intent, &error)) {
            std::printf("wallpaper capture setup: %s\n", error.c_str()); return false;
        }
        if (unknown_effect == 12 || unknown_effect == 13 || unknown_effect == 14 || unknown_effect == 15 ||
            unknown_effect == 17 || unknown_effect == 18 || unknown_effect == 19 ||
            unknown_effect == 20 || unknown_effect == 21) {
            Bytes wallpaper_capture_result;
            if (!encode_control_cleanup_wallpaper_result(
                    {1, WallpaperApi::Capture, 2, 0, L"C:\\wallpaper-baseline.jpg"}, wallpaper_capture_result, &error) ||
                !journal->effect_result(original.session_id, 204, 1, wallpaper_capture_result, &error)) {
                std::printf("wallpaper capture result setup: %s\n", error.c_str()); return false;
            }
        } else if (!journal->retire(original.session_id, 204, &error) ||
            !journal->effect_not_submitted(original.session_id, 204, 1, wallpaper_capture_intent, &error)) {
            std::printf("wallpaper NotSubmitted setup: %s\n", error.c_str()); return false;
        }
        if (unknown_effect == 12 || unknown_effect == 13 || unknown_effect == 14 || unknown_effect == 15 ||
            unknown_effect == 17 || unknown_effect == 18 || unknown_effect == 19 ||
            unknown_effect == 20 || unknown_effect == 21) {
            Bytes lease_acquire{'C','W','A','1'};
            const auto append_field = [&](const std::string& value) {
                adjudication_number(lease_acquire, value.size(), 2);
                lease_acquire.insert(lease_acquire.end(), value.begin(), value.end());
            };
            append_field(std::string(32, 'd')); append_field(std::string(32, 'c'));
            adjudication_number(lease_acquire, 1, 1); adjudication_number(lease_acquire, 0); adjudication_number(lease_acquire, 1);
            Bytes lease_result{'C','W','B','1'};
            adjudication_number(lease_result, 1, 1); adjudication_number(lease_result, 0);
            adjudication_number(lease_result, unknown_effect == 13 ? 2 : 1); adjudication_number(lease_result, 1);
            if (!journal->effect_intent(original.session_id, 206, 1, lease_acquire, &error) ||
                !journal->effect_result(original.session_id, 206, 1, lease_result, &error)) {
                std::printf("wallpaper successful lease setup: %s\n", error.c_str()); return false;
            }
            if (unknown_effect == 14 || unknown_effect == 15 || unknown_effect == 17 ||
                unknown_effect == 18 || unknown_effect == 19 || unknown_effect == 20 || unknown_effect == 21) {
                Bytes lease_release{'C','W','A','1'};
                const auto append_release_field = [&](const std::string& value) {
                    adjudication_number(lease_release, value.size(), 2);
                    lease_release.insert(lease_release.end(), value.begin(), value.end());
                };
                append_release_field(std::string(32, 'd')); append_release_field(std::string(32, 'c'));
                adjudication_number(lease_release, 0, 1); adjudication_number(lease_release, 1); adjudication_number(lease_release, 2);
                Bytes release_result{'C','W','B','1'};
                adjudication_number(release_result, 0, 1); adjudication_number(release_result, 1);
                adjudication_number(release_result, unknown_effect == 15 ? 2 : 0); adjudication_number(release_result, 2);
                if (!journal->retire(original.session_id, 206, &error) ||
                    !journal->cleanup_intent(original.session_id, 206, 2, lease_release, &error) ||
                    ((unknown_effect != 18 && unknown_effect != 19) &&
                        !journal->effect_result(original.session_id, 206, 2, release_result, &error))) {
                    std::printf("wallpaper successful lease release setup: %s\n", error.c_str()); return false;
                }
                if (unknown_effect == 17 || unknown_effect == 20 || unknown_effect == 21) {
                    Bytes reacquire{'C','W','A','1'};
                    const auto append_reacquire_field = [&](const std::string& value) {
                        adjudication_number(reacquire, value.size(), 2);
                        reacquire.insert(reacquire.end(), value.begin(), value.end());
                    };
                    append_reacquire_field(std::string(32, 'd')); append_reacquire_field(std::string(32, 'c'));
                    adjudication_number(reacquire, 1, 1); adjudication_number(reacquire, 0); adjudication_number(reacquire, 3);
                    Bytes reacquire_result{'C','W','B','1'};
                    adjudication_number(reacquire_result, 1, 1); adjudication_number(reacquire_result, 0);
                    adjudication_number(reacquire_result, 1); adjudication_number(reacquire_result, 3);
                    if (!journal->cleanup_intent(original.session_id, 206, 3, reacquire, &error) ||
                        (unknown_effect != 20 && !journal->effect_result(original.session_id, 206, 3, reacquire_result, &error))) {
                        std::printf("wallpaper sequence 3 setup: %s\n", error.c_str()); return false;
                    }
                    if (unknown_effect == 21) {
                        Bytes rerelease{'C','W','A','1'};
                        const auto append_rerelease_field = [&](const std::string& value) {
                            adjudication_number(rerelease, value.size(), 2);
                            rerelease.insert(rerelease.end(), value.begin(), value.end());
                        };
                        append_rerelease_field(std::string(32, 'd')); append_rerelease_field(std::string(32, 'c'));
                        adjudication_number(rerelease, 0, 1); adjudication_number(rerelease, 1); adjudication_number(rerelease, 4);
                        Bytes rerelease_result{'C','W','B','1'};
                        adjudication_number(rerelease_result, 0, 1); adjudication_number(rerelease_result, 1);
                        adjudication_number(rerelease_result, 0); adjudication_number(rerelease_result, 4);
                        if (!journal->cleanup_intent(original.session_id, 206, 4, rerelease, &error) ||
                            !journal->effect_result(original.session_id, 206, 4, rerelease_result, &error)) {
                            std::printf("wallpaper sequence 4 setup: %s\n", error.c_str()); return false;
                        }
                    }
                }
            }
        }
        if (unknown_effect == 19) {
            WallpaperIntent remove{std::string(32, 'c'), wallpaper_desktop, 2, WallpaperApi::Remove, {}, false};
            Bytes remove_intent;
            if (!encode_control_cleanup_wallpaper_intent(remove, remove_intent, &error) ||
                !journal->effect_intent(original.session_id, 204, 2, remove_intent, &error)) {
                std::printf("unknown Wallpaper baseline setter setup: %s\n", error.c_str()); return false;
            }
        }
        if (unknown_effect == 10) {
            Bytes lease_acquire{'C','W','A','1'};
            const auto append_field = [&](const std::string& value) {
                adjudication_number(lease_acquire, value.size(), 2);
                lease_acquire.insert(lease_acquire.end(), value.begin(), value.end());
            };
            append_field(std::string(32, 'd')); append_field(std::string(32, 'c'));
            adjudication_number(lease_acquire, 1, 1); adjudication_number(lease_acquire, 0); adjudication_number(lease_acquire, 1);
            if (!journal->effect_intent(original.session_id, 206, 1, lease_acquire, &error) ||
                !journal->retire(original.session_id, 206, &error) ||
                !journal->effect_not_submitted(original.session_id, 206, 1, lease_acquire, &error)) {
                std::printf("wallpaper lease acquire NotSubmitted setup: %s\n", error.c_str()); return false;
            }
        }
        if ((unknown_effect == 9 || unknown_effect == 10) && (!journal->retire(original.session_id, 18, &error) ||
            !journal->retire(original.session_id, 28, &error) || !journal->retire(original.session_id, 29, &error))) {
            std::printf("application scope retirement: %s\n", error.c_str()); return false;
        }

        const auto power_preparation_for = [&](char id) {
            Bytes preparation{'C','P','L','1'};
            adjudication_number(preparation, 16 + static_cast<uint8_t>(ControlCleanupResourceKind::Power));
            preparation.insert(preparation.end(), 32, static_cast<uint8_t>(id));
            adjudication_number(preparation, 1, 1); adjudication_number(preparation, sizeof(void*), 1);
            return preparation;
        };
        const auto mismatched_power_preparation = power_preparation_for('e');
        if (!prepare_actual(208, ControlCleanupResourceKind::Power, mismatched_power_preparation)) {
            std::printf("mismatched power preparation setup: %s\n", error.c_str()); return false;
        }
        auto mismatched_power = power_create; mismatched_power.object_id = std::string(32, 'f');
        mismatched_power.reason = "chast: an authenticated remote session is active [" + mismatched_power.object_id + "]";
        Bytes mismatched_power_intent;
        if (!encode_control_cleanup_power_intent(mismatched_power, mismatched_power_intent, &error) ||
            !journal->retire(original.session_id, 208, &error) ||
            !journal->effect_not_submitted(original.session_id, 208, 1, mismatched_power_intent, &error)) {
            std::printf("mismatched power NotSubmitted setup: %s\n", error.c_str()); return false;
        }

        const auto later_power_preparation = power_preparation_for('d');
        if (!prepare_actual(209, ControlCleanupResourceKind::Power, later_power_preparation)) {
            std::printf("later power preparation setup: %s\n", error.c_str()); return false;
        }
        auto prior_create = power_create; prior_create.object_id = std::string(32, 'd');
        prior_create.reason = "chast: an authenticated remote session is active [" + prior_create.object_id + "]";
        Bytes prior_create_intent; Bytes prior_create_result;
        if (!encode_control_cleanup_power_intent(prior_create, prior_create_intent, &error) ||
            !journal->effect_intent(original.session_id, 209, 1, prior_create_intent, &error) ||
            !encode_control_cleanup_power_result({1, PowerRequestApi::Create, 0x1234, 0, true}, prior_create_result, &error) ||
            !journal->effect_result(original.session_id, 209, 1, prior_create_result, &error)) {
            std::printf("prior power result setup: %s\n", error.c_str()); return false;
        }
        PowerRequestIntent later_set; later_set.object_id = prior_create.object_id; later_set.sequence = 2;
        later_set.api = PowerRequestApi::Set; later_set.requirement = PowerRequestRequirement::System;
        later_set.handle_value = 0x1234; Bytes later_set_intent;
        if (!encode_control_cleanup_power_intent(later_set, later_set_intent, &error) ||
            !journal->retire(original.session_id, 209, &error) ||
            !journal->effect_not_submitted(original.session_id, 209, 2, later_set_intent, &error)) {
            std::printf("later power NotSubmitted setup: %s\n", error.c_str()); return false;
        }
    }
    ExitProcess(0);
    return true;
}
struct AdjudicationFixture {
    Scratch scratch;
    Process child;
    ControlCleanupAdjudicationRequest request;
    std::unique_ptr<Policy> policy;
    std::shared_ptr<HostSecurity> security;
    std::string error;
    explicit AdjudicationFixture(std::filesystem::path base = {}) : scratch(std::move(base)) {}
    bool source(ControlCleanupJournalOptions options = {}) {
        request.journal = open_lineage_source(scratch.base, &error);
        if (!request.journal || !capture_control_cleanup_process(request.owner, &error)) return false;
        if (options.write_checkpoint || options.store_observer || options.max_records != 65536 || options.max_sessions != 1024 || options.max_resources != 4096) {
            const auto identity = request.journal->sessions().front().context.store;
            request.journal.reset();
            request.journal = ControlCleanupJournal::open((scratch.base / "producer" / "journal").wstring(), identity, &error, std::move(options));
            if (!request.journal) return false;
        }
        const auto snapshot = request.journal->store_history(&error);
        const auto lineage = snapshot ? ControlCleanupRecoveryLineage::read(snapshot, std::string(32, '2'), &error) : nullptr;
        request.producers = lineage ? ControlCleanupRecoveryProducerSet::observe(lineage, &error) : nullptr;
        if (!request.producers) return false;
        request.owner.store = lineage->original().context.store;
        request.owner.session_id = generate_control_cleanup_id(); request.owner.runtime_id = generate_control_cleanup_id(); request.owner.connection_id = 129;
        request.owner.subject = "alice"; request.owner.revision.fill(9); request.owner.policy_serial = 17;
        policy = std::make_unique<Policy>(scratch.base / "adjudication-policy.json", request.owner); policy->write();
        HostSecurity::Config cfg; cfg.mode = HostAuthMode::Password; cfg.password_hash = hash_password("recovery-password"); cfg.default_permissions = permissions;
        cfg.device_id = request.owner.store.host_id; cfg.host_fingerprint = request.owner.store.host_fingerprint; cfg.policy_state = policy->path.string();
        cfg.access_issuer = policy->value.issuer; cfg.access_kid = policy->value.key_id; Bytes key;
        ticket_test::ed25519_public_key(ticket_test::sequential_seed(0), &key); cfg.access_public_key = encode_ticket_base64url(key);
        security = std::make_shared<HostSecurity>(cfg); return true;
    }
    bool ready(unsigned mode = 0, ControlCleanupJournalOptions options = {}, bool prior_adjudication = false) {
        const auto flag = prior_adjudication ? L"--produce-adjudication" : L"--produce-lineage";
        DWORD code = 99;
        return child.launch(std::wstring(flag) + L" \"" + scratch.base.wstring() + L"\" " + std::to_wstring(mode)) &&
            WaitForSingleObject(child.value.hProcess, 15000) == WAIT_OBJECT_0 && GetExitCodeProcess(child.value.hProcess, &code) && !code && source(std::move(options));
    }
    bool ready_wallpaper_baseline(unsigned mode = 0) {
        DWORD code = 99;
        return child.launch(L"--produce-wallpaper-baseline \"" + scratch.base.wstring() + L"\" " + std::to_wstring(mode)) &&
            WaitForSingleObject(child.value.hProcess, 15000) == WAIT_OBJECT_0 &&
            GetExitCodeProcess(child.value.hProcess, &code) && !code && source();
    }
    bool ready_clean_lineage() {
        DWORD code = 99;
        return child.launch(L"--produce-clean-adjudication-lineage \"" + scratch.base.wstring() + L"\"") &&
            WaitForSingleObject(child.value.hProcess, 15000) == WAIT_OBJECT_0 &&
            GetExitCodeProcess(child.value.hProcess, &code) && !code && source();
    }
    bool ready_unended_verified_lineage() {
        DWORD code = 99;
        return child.launch(L"--produce-unended-verified-adjudication-lineage \"" + scratch.base.wstring() + L"\"") &&
            WaitForSingleObject(child.value.hProcess, 15000) == WAIT_OBJECT_0 &&
            GetExitCodeProcess(child.value.hProcess, &code) && !code && source();
    }
    bool ready_never_submitted(int unknown_effect) {
        DWORD code = 99;
        return child.launch(L"--produce-never-submitted-lineage \"" + scratch.base.wstring() + L"\" " + std::to_wstring(unknown_effect)) &&
            WaitForSingleObject(child.value.hProcess, 15000) == WAIT_OBJECT_0 &&
            GetExitCodeProcess(child.value.hProcess, &code) && !code && source();
    }
    bool ready_barrier_only(bool pid_reused, bool terminal = true) {
        const auto root = scratch.base / "producer" / "journal";
        std::filesystem::create_directories(root.parent_path());
        ControlCleanupContext original;
        if (!capture_control_cleanup_process(original, &error)) return false;
        original.store.host_id = "observed-receiver-fixture"; original.store.host_fingerprint = std::string(64, 'a');
        original.runtime_id = std::string(32, '1'); original.session_id = std::string(32, '2'); original.connection_id = 129;
        original.subject = "alice"; original.revision.fill(9); original.policy_serial = 17;
        if (pid_reused) --original.process_created; else original.process_id = UINT32_MAX;
        if (!harden_machine_state_directory(root.wstring(), &error)) return false;
        std::shared_ptr<ControlCleanupJournal> journal = ControlCleanupJournal::open(root.wstring(), original.store, &error);
        const auto kind = ControlCleanupResourceKind::ClipboardStaging;
        const auto application = 16 + static_cast<uint8_t>(kind);
        const bool begun = journal && journal->begin(original, &error) && journal->prepare(original.session_id, application, kind, {1}, &error) &&
            journal->effect_intent(original.session_id, application, 1, {'C','S','I','1',static_cast<uint8_t>(kind)}, &error);
        auto barrier = begun ? ControlCleanupBarrierJournal::allocate(journal, original, 77,
            ControlCleanupResourceKind::ClipboardStaging, 1, [] { return CleanupBarrierProof{true, true, Bytes{'T','E','S','T'}}; }, &error) : nullptr;
        if (!barrier || !barrier->prepare(&error)) return false;
        if (terminal) { barrier->seal(); if (!barrier->poll(&error)) return false; }
        barrier.reset(); journal.reset();
        return source();
    }
    bool ready_verified_receiver() {
        DWORD code = 99;
        return child.launch(L"--produce-verified-receiver \"" + scratch.base.wstring() + L"\"") &&
            WaitForSingleObject(child.value.hProcess, 15000) == WAIT_OBJECT_0 && GetExitCodeProcess(child.value.hProcess, &code) && !code && source();
    }
    bool ready_open_final_receiver() {
        DWORD code = 99;
        return child.launch(L"--produce-open-final-receiver \"" + scratch.base.wstring() + L"\"") &&
            WaitForSingleObject(child.value.hProcess, 15000) == WAIT_OBJECT_0 && GetExitCodeProcess(child.value.hProcess, &code) && !code && source();
    }
    bool ready_cancelled_receiver() {
        DWORD code = 99;
        return child.launch(L"--produce-cancelled-receiver \"" + scratch.base.wstring() + L"\"") &&
            WaitForSingleObject(child.value.hProcess, 15000) == WAIT_OBJECT_0 && GetExitCodeProcess(child.value.hProcess, &code) && !code && source();
    }
    bool ready_cancelled_receiver_before_terminal() {
        DWORD code = 99;
        return child.launch(L"--produce-cancelled-receiver-before-terminal \"" + scratch.base.wstring() + L"\"") &&
            WaitForSingleObject(child.value.hProcess, 15000) == WAIT_OBJECT_0 && GetExitCodeProcess(child.value.hProcess, &code) && !code && source();
    }
    bool ready_multiple_final_receivers() {
        DWORD code = 99;
        if (!child.launch(L"--produce-multiple-final-receivers \"" + scratch.base.wstring() + L"\"") ||
            WaitForSingleObject(child.value.hProcess, 15000) != WAIT_OBJECT_0 || !GetExitCodeProcess(child.value.hProcess, &code)) return false;
        if (code) { std::printf("multiple receiver producer exit code: %lu\n", code); return false; }
        return source();
    }
    bool ready_predecessor_tree(bool unknown_input = false) {
        DWORD code = 99;
        return child.launch(L"--produce-complete-multiple-tree \"" + scratch.base.wstring() + L"\" " +
            std::to_wstring(unknown_input ? 1 : 0)) &&
            WaitForSingleObject(child.value.hProcess, 30000) == WAIT_OBJECT_0 && GetExitCodeProcess(child.value.hProcess, &code) && !code && source();
    }
    bool ready_scoped_barriers() {
        DWORD code = 99;
        return child.launch(L"--produce-scoped-barriers \"" + scratch.base.wstring() + L"\"") &&
            WaitForSingleObject(child.value.hProcess, 30000) == WAIT_OBJECT_0 &&
            GetExitCodeProcess(child.value.hProcess, &code) && !code && source();
    }
    bool ready_bad_logical_participant(uint8_t role, bool bad_preparation) {
        DWORD code = 99;
        return child.launch(L"--produce-bad-logical-participant \"" + scratch.base.wstring() + L"\" " +
            std::to_wstring(role) + L" " + (bad_preparation ? L"1" : L"0")) &&
            WaitForSingleObject(child.value.hProcess, 30000) == WAIT_OBJECT_0 && GetExitCodeProcess(child.value.hProcess, &code) && !code && source();
    }
    Hello ticket(const ControlCleanupAdjudicationRequest& r, const std::string& id, uint32_t mask = permissions, bool legacy = false) {
        ControlCleanupReceiveRecoveryRequest input; input.owner = r.owner; return hello(input, id, mask, "alice", legacy);
    }
    std::shared_ptr<const ControlCleanupAdjudicationGrant> grant(const std::string& id, const ControlCleanupAdjudicationRequest* changed = nullptr) {
        const auto& r = changed ? *changed : request; auto h = ticket(r, id);
        return security->authorize_cleanup_adjudication(r, h.value, "127.0.0.1:49300", now, &h.ticket, &error);
    }
};
bool produce_wallpaper_baseline(const std::filesystem::path& base, unsigned mode) {
    const auto producer = base / "producer"; const auto root = producer / "journal";
    std::error_code ec; std::filesystem::create_directories(producer, ec);
    ControlCleanupContext context; std::string error;
    context.store.host_id = "observed-receiver-fixture"; context.store.host_fingerprint = std::string(64, 'a');
    context.runtime_id = std::string(32, '1'); context.session_id = std::string(32, '2'); context.connection_id = 1;
    context.subject = "alice"; context.revision.fill(8); context.policy_serial = 17;
    if (ec || !capture_control_cleanup_process(context, &error) || !harden_machine_state_directory(root.wstring(), &error)) return false;
    auto journal = ControlCleanupJournal::open(root.wstring(), context.store, &error);
    if (!journal || !journal->begin(context, &error) ||
        !journal->prepare(context.session_id, 28, ControlCleanupResourceKind::Wallpaper, {'C','S','P','1',12}, &error) ||
        !journal->effect_intent(context.session_id, 28, 1, {'C','S','I','1',12}, &error) ||
        !journal->effect_result(context.session_id, 28, 1, {'C','S','R','1',12}, &error)) return false;
    const auto object = generate_control_cleanup_id();
    WallpaperDesktopContext desktop{context.process_id, context.os_session_id, context.process_created,
        context.store.owner_sid, "WinSta0", "Default"};
    Bytes preparation{'C','W','L','1'}; adjudication_number(preparation, 28);
    preparation.insert(preparation.end(), object.begin(), object.end());
    adjudication_number(preparation, desktop.process_id, 4); adjudication_number(preparation, desktop.os_session_id, 4);
    adjudication_number(preparation, desktop.process_created);
    const auto field = [&](const std::string& value) {
        adjudication_number(preparation, value.size(), 2); preparation.insert(preparation.end(), value.begin(), value.end());
    };
    field(desktop.owner_sid); field(desktop.window_station); field(desktop.desktop);
    if (!journal->prepare_with_cleanup(context.session_id, 204, ControlCleanupResourceKind::Wallpaper, preparation, 64, &error)) return false;
    const std::wstring baseline = L"C:\\synthetic\\wallpaper-baseline.png";
    WallpaperIntent capture{object, desktop, 1, WallpaperApi::Capture, {}, false}; Bytes intent, result;
    if (!encode_control_cleanup_wallpaper_intent(capture, intent, &error) ||
        !journal->effect_intent(context.session_id, 204, 1, intent, &error) ||
        !encode_control_cleanup_wallpaper_result({1, WallpaperApi::Capture, 1, 0, baseline}, result, &error) ||
        !journal->effect_result(context.session_id, 204, 1, result, &error)) return false;
    if (mode == 2) ExitProcess(0); // Capture succeeded, but no Remove intent was submitted.
    WallpaperIntent remove{object, desktop, 2, WallpaperApi::Remove, {}, false};
    if (!encode_control_cleanup_wallpaper_intent(remove, intent, &error) ||
        !journal->effect_intent(context.session_id, 204, 2, intent, &error)) return false;
    if (mode == 1) ExitProcess(0); // Leave the original setter result unknown.
    if (!encode_control_cleanup_wallpaper_result({2, WallpaperApi::Remove, 1, 0, {}}, result, &error) ||
        !journal->effect_result(context.session_id, 204, 2, result, &error)) return false;
    ExitProcess(0);
    return true;
}
bool produce_wallpaper_baseline_successor(const std::filesystem::path& base, unsigned mode) {
    AdjudicationFixture f(base);
    if (!f.source()) { std::printf("Wallpaper successor source: %s\n", f.error.c_str()); return false; }
    const auto root = f.request.producers->lineage()->original().context.session_id;
    auto claim = f.request.journal->claim_adjudication(*f.security,
        f.grant("wallpaper-baseline-successor-" + std::to_string(mode) + "-" + generate_control_cleanup_id()), now, &f.error);
    if (!claim) { std::printf("Wallpaper successor claim: %s\n", f.error.c_str()); return false; }
    const auto original_session = std::find_if(claim->lineage().sessions().begin(), claim->lineage().sessions().end(),
        [&](const auto* session) { return session->context.session_id == root; });
    if (original_session == claim->lineage().sessions().end()) return false;
    const auto original_resource = std::find_if((*original_session)->resources.begin(), (*original_session)->resources.end(),
        [](const auto& resource) { return resource.id == 204; });
    if (original_resource == (*original_session)->resources.end()) return false;
    const auto original_snapshot = *original_resource;
    std::vector<WallpaperApi> calls;
    const std::wstring baseline = L"C:\\synthetic\\wallpaper-baseline.png";
    WallpaperApiProvider api = [&](const WallpaperIntent& intent) -> WallpaperApiReturn {
        calls.push_back(intent.api);
        if (mode == 0) throw std::runtime_error("successor query result lost");
        if (mode == 1) {
            if (intent.api == WallpaperApi::QueryCurrent) return {1, 0, {}};
            throw std::runtime_error("successor restore result lost");
        }
        if (mode == 3) {
            if (intent.api == WallpaperApi::QueryCurrent && calls.size() == 1) return {1, 0, {}};
            if (intent.api == WallpaperApi::Restore) return {1, 0, {}};
            throw std::runtime_error("successor verification query result lost");
        }
        if (intent.api == WallpaperApi::QueryCurrent) return {1, 0, baseline};
        return {1, 0, {}};
    };
    WallpaperDesktopProvider desktop = [&](WallpaperDesktopContext& out, std::string*) {
        out = {claim->owner().process_id, claim->owner().os_session_id, claim->owner().process_created,
            claim->owner().store.owner_sid, "WinSta0", "Default"};
        return true;
    };
    const bool recovered = claim->recover_wallpaper_baselines(*f.security, now, api, desktop, &f.error);
    const auto before_finalize = f.request.journal->sequence();
    const bool finalized = claim->finalize(*f.security, now, &f.error);
    const auto sessions = f.request.journal->sessions();
    const auto source_owner = std::find_if(sessions.begin(), sessions.end(), [&](const auto& session) {
        return session.context.session_id == root;
    });
    const auto source = source_owner == sessions.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
        std::find_if(source_owner->resources.begin(), source_owner->resources.end(), [](const auto& resource) { return resource.id == 204; });
    const bool source_unchanged = source_owner != sessions.end() && source != source_owner->resources.end() &&
        *source == original_snapshot;
    const auto claimant = std::find_if(sessions.begin(), sessions.end(), [&](const auto& session) {
        return session.context == claim->owner();
    });
    bool pending_expected_operation = false;
    const auto check_pending_operation = [&](const ControlCleanupResource& resource) {
        if (resource.prepared.size() < 4 || !std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CWO1") ||
            !resource.effect_pending || !resource.effect_result.empty()) return false;
        WallpaperIntent intent;
        return decode_control_cleanup_wallpaper_intent(resource.effect_intent, intent, nullptr) &&
            (mode == 2 || intent.api == (mode == 1 ? WallpaperApi::Restore : WallpaperApi::QueryCurrent));
    };
    if (mode == 2) {
        for (const auto* prior : claim->lineage().sessions()) for (const auto& resource : prior->resources)
            pending_expected_operation |= check_pending_operation(resource);
    } else if (claimant != sessions.end()) {
        pending_expected_operation = std::any_of(claimant->resources.begin(), claimant->resources.end(), check_pending_operation);
    }
    const auto baseline_participant = claimant == sessions.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
        std::find_if(claimant->resources.begin(), claimant->resources.end(), [&](const auto& resource) {
            return resource.id == ControlCleanupAdjudicationClaim::participant_resource_id(root, 204, 18);
        });
    const auto baseline_certificate = claimant == sessions.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
        std::find_if(claimant->resources.begin(), claimant->resources.end(), [&](const auto& resource) {
            return resource.id == ControlCleanupAdjudicationClaim::participant_resource_id(root, 204, 13);
        });
    const bool mode_calls = mode == 0 ? calls == std::vector<WallpaperApi>{WallpaperApi::QueryCurrent} :
        mode == 1 ? calls == std::vector<WallpaperApi>{WallpaperApi::QueryCurrent, WallpaperApi::Restore} :
        mode == 2 ? calls.empty() :
        mode == 3 ? calls == std::vector<WallpaperApi>{WallpaperApi::QueryCurrent, WallpaperApi::Restore, WallpaperApi::QueryCurrent} :
        std::find(calls.begin(), calls.end(), WallpaperApi::Restore) == calls.end();
    unsigned failure_bits = 0;
    if (finalized) failure_bits |= 1;
    if (f.request.journal->sequence() != before_finalize) failure_bits |= 2;
    if (!source_unchanged) failure_bits |= 4;
    if (!pending_expected_operation) failure_bits |= 8;
    if (!mode_calls) failure_bits |= 16;
    if (recovered) failure_bits |= 32;
    if (mode == 2 && (claimant == sessions.end() || baseline_participant != claimant->resources.end() ||
        baseline_certificate != claimant->resources.end())) failure_bits |= 64;
    ExitProcess(failure_bits);
}
void wallpaper_baseline_successor_recovery() {
    const std::wstring baseline = L"C:\\synthetic\\wallpaper-baseline.png";
    {
        AdjudicationFixture f;
        if (!f.ready_wallpaper_baseline()) { std::printf("Wallpaper baseline source: %s\n", f.error.c_str()); check(false, "synthetic exited CWL1 baseline history opens"); return; }
        auto grant = f.grant("wallpaper-baseline-successor");
        auto claim = grant ? f.request.journal->claim_adjudication(*f.security, grant, now, &f.error) : nullptr;
        std::wstring live; std::vector<WallpaperApi> calls;
        WallpaperApiProvider api = [&](const WallpaperIntent& intent) {
            calls.push_back(intent.api);
            if (intent.api == WallpaperApi::Restore) { live = intent.target; return WallpaperApiReturn{1, 0, {}}; }
            return WallpaperApiReturn{1, 0, live};
        };
        WallpaperDesktopProvider desktop = [&](WallpaperDesktopContext& out, std::string*) {
            if (!claim) return false;
            out = {claim->owner().process_id, claim->owner().os_session_id, claim->owner().process_created,
                claim->owner().store.owner_sid, "WinSta0", "Default"}; return true;
        };
        const bool recovered = claim && claim->recover_wallpaper_baselines(*f.security, now, api, desktop, &f.error);
        const bool finalized = recovered && claim->finalize(*f.security, now, &f.error);
        const bool replayed = finalized && f.request.journal->reconcile(&f.error);
        const auto sessions = f.request.journal->sessions();
        const auto original = std::find_if(sessions.begin(), sessions.end(), [](const auto& session) {
            return session.context.session_id == std::string(32, '2');
        });
        const auto claimant = claim ? std::find_if(sessions.begin(), sessions.end(), [&](const auto& session) {
            return session.context == claim->owner();
        }) : sessions.end();
        const auto proof = claimant == sessions.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
            std::find_if(claimant->resources.begin(), claimant->resources.end(), [&](const auto& resource) {
                return resource.id == ControlCleanupAdjudicationClaim::participant_resource_id(std::string(32, '2'), 204, 18);
            });
        check(replayed && live == baseline && calls == std::vector<WallpaperApi>{WallpaperApi::QueryCurrent,
                WallpaperApi::Restore, WallpaperApi::QueryCurrent} && original != sessions.end() && original->verified() &&
            claimant != sessions.end() && claimant->verified() && proof != claimant->resources.end() &&
            proof->prepared.size() >= 4 && std::equal(proof->prepared.begin(), proof->prepared.begin() + 4, "CWP3"),
            "successor queries the exact desktop, restores only an empty wallpaper, verifies it, and replays finalization");
    }
    {
        AdjudicationFixture f;
        if (!f.ready_wallpaper_baseline(1)) { check(false, "unknown original wallpaper result fixture opens"); return; }
        auto grant = f.grant("wallpaper-baseline-unknown-original");
        auto claim = grant ? f.request.journal->claim_adjudication(*f.security, grant, now, &f.error) : nullptr;
        unsigned calls = 0;
        WallpaperApiProvider api = [&](const WallpaperIntent&) { ++calls; return WallpaperApiReturn{1, 0, baseline}; };
        WallpaperDesktopProvider desktop = [&](WallpaperDesktopContext& out, std::string*) {
            if (!claim) return false;
            out = {claim->owner().process_id, claim->owner().os_session_id, claim->owner().process_created,
                claim->owner().store.owner_sid, "WinSta0", "Default"}; return true;
        };
        const auto before = f.request.journal->sequence();
        const bool accepted = claim && claim->recover_wallpaper_baselines(*f.security, now, api, desktop, &f.error);
        const auto sessions = f.request.journal->sessions();
        const auto original = std::find_if(sessions.begin(), sessions.end(), [](const auto& session) {
            return session.context.session_id == std::string(32, '2');
        });
        const auto source = original == sessions.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
            std::find_if(original->resources.begin(), original->resources.end(), [](const auto& resource) { return resource.id == 204; });
        check(accepted && calls == 0 && f.request.journal->sequence() == before && original != sessions.end() &&
            source != original->resources.end() && source->effect_pending,
            "unknown original Wallpaper setter result remains pending and is never replayed by a successor");
    }
    {
        AdjudicationFixture f;
        if (!f.ready_wallpaper_baseline()) { check(false, "known successor query restart fixture opens"); return; }
        auto grant = f.grant("wallpaper-baseline-known-query-restart");
        auto claim = grant ? f.request.journal->claim_adjudication(*f.security, grant, now, &f.error) : nullptr;
        std::wstring live; std::vector<WallpaperApi> calls; unsigned desktop_calls = 0;
        bool allow_desktop = false;
        WallpaperApiProvider api = [&](const WallpaperIntent& intent) {
            calls.push_back(intent.api);
            if (intent.api == WallpaperApi::Restore) { live = intent.target; return WallpaperApiReturn{1, 0, {}}; }
            return WallpaperApiReturn{1, 0, live};
        };
        WallpaperDesktopProvider desktop = [&](WallpaperDesktopContext& out, std::string*) {
            if (!claim) return false;
            ++desktop_calls;
            out = {claim->owner().process_id, claim->owner().os_session_id, claim->owner().process_created,
                claim->owner().store.owner_sid, "WinSta0", "Default"};
            return allow_desktop || desktop_calls != 3;
        };
        const bool first_attempt = claim && claim->recover_wallpaper_baselines(*f.security, now, api, desktop, &f.error);
        const bool replayed = f.request.journal->reconcile(&f.error);
        allow_desktop = true;
        const bool resumed = replayed && claim && claim->recover_wallpaper_baselines(*f.security, now, api, desktop, &f.error);
        const bool finalized = resumed && claim->finalize(*f.security, now, &f.error);
        check(!first_attempt && replayed && resumed && finalized && live == baseline && calls ==
            std::vector<WallpaperApi>{WallpaperApi::QueryCurrent, WallpaperApi::Restore, WallpaperApi::QueryCurrent},
            "retry rebuilds a known terminal query and continues without repeating it");
    }
    {
        AdjudicationFixture f;
        if (!f.ready_wallpaper_baseline()) { check(false, "not-submitted successor query retry fixture opens"); return; }
        auto grant = f.grant("wallpaper-baseline-not-submitted-query-retry");
        auto claim = grant ? f.request.journal->claim_adjudication(*f.security, grant, now, &f.error) : nullptr;
        std::wstring live; std::vector<WallpaperApi> calls; unsigned desktop_calls = 0;
        WallpaperApiProvider api = [&](const WallpaperIntent& intent) {
            calls.push_back(intent.api);
            if (intent.api == WallpaperApi::Restore) { live = intent.target; return WallpaperApiReturn{1, 0, {}}; }
            return WallpaperApiReturn{1, 0, live};
        };
        WallpaperDesktopProvider desktop = [&](WallpaperDesktopContext& out, std::string*) {
            if (!claim) return false;
            ++desktop_calls;
            out = {claim->owner().process_id, claim->owner().os_session_id, claim->owner().process_created,
                claim->owner().store.owner_sid, "WinSta0", "Default"};
            if (desktop_calls == 2) { out.desktop = "ChangedDuringIntent"; return true; }
            return true;
        };
        const bool first_attempt = claim && claim->recover_wallpaper_baselines(*f.security, now, api, desktop, &f.error);
        const auto after_first_attempt = f.request.journal->sessions();
        const auto first_owner = claim ? std::find_if(after_first_attempt.begin(), after_first_attempt.end(), [&](const auto& session) {
            return session.context == claim->owner();
        }) : after_first_attempt.end();
        const bool persisted_not_submitted = first_owner != after_first_attempt.end() &&
            std::any_of(first_owner->resources.begin(), first_owner->resources.end(), [](const auto& resource) {
                return resource.prepared.size() >= 4 && std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CWO1") &&
                    resource.effect_not_submitted && resource.disposition == ControlCleanupDisposition::Verified;
            });
        const bool replayed = f.request.journal->reconcile(&f.error);
        const bool resumed = replayed && claim && claim->recover_wallpaper_baselines(*f.security, now, api, desktop, &f.error);
        const bool finalized = resumed && claim->finalize(*f.security, now, &f.error);
        const bool final_replay = finalized && f.request.journal->reconcile(&f.error);
        check(!first_attempt && persisted_not_submitted && replayed && resumed && final_replay && live == baseline && calls ==
            std::vector<WallpaperApi>{WallpaperApi::QueryCurrent, WallpaperApi::Restore, WallpaperApi::QueryCurrent},
            "known not-submitted successor intent remains terminal and a fresh fenced attempt completes after replay");
    }
    {
        AdjudicationFixture f;
        if (!f.ready_wallpaper_baseline()) { check(false, "external-change Wallpaper fixture opens"); return; }
        auto grant = f.grant("wallpaper-baseline-external-change");
        auto claim = grant ? f.request.journal->claim_adjudication(*f.security, grant, now, &f.error) : nullptr;
        const std::wstring external = L"C:\\synthetic\\external.png"; std::vector<WallpaperApi> calls;
        WallpaperApiProvider api = [&](const WallpaperIntent& intent) {
            calls.push_back(intent.api); return WallpaperApiReturn{1, 0, external};
        };
        WallpaperDesktopProvider desktop = [&](WallpaperDesktopContext& out, std::string*) {
            if (!claim) return false;
            out = {claim->owner().process_id, claim->owner().os_session_id, claim->owner().process_created,
                claim->owner().store.owner_sid, "WinSta0", "Default"}; return true;
        };
        const bool recovered = claim && claim->recover_wallpaper_baselines(*f.security, now, api, desktop, &f.error);
        const bool finalized = recovered && claim->finalize(*f.security, now, &f.error);
        check(finalized && calls == std::vector<WallpaperApi>{WallpaperApi::QueryCurrent},
            "successor preserves a nonempty external Wallpaper change without invoking the setter");
    }
    {
        AdjudicationFixture f;
        if (!f.ready_wallpaper_baseline()) { check(false, "unknown successor setter fixture opens"); return; }
        auto grant = f.grant("wallpaper-baseline-unknown-successor-setter");
        auto claim = grant ? f.request.journal->claim_adjudication(*f.security, grant, now, &f.error) : nullptr;
        std::wstring live; std::vector<WallpaperApi> calls;
        WallpaperApiProvider api = [&](const WallpaperIntent& intent) -> WallpaperApiReturn {
            calls.push_back(intent.api);
            if (intent.api == WallpaperApi::Restore) throw std::runtime_error("synthetic lost setter result");
            return {1, 0, live};
        };
        WallpaperDesktopProvider desktop = [&](WallpaperDesktopContext& out, std::string*) {
            if (!claim) return false;
            out = {claim->owner().process_id, claim->owner().os_session_id, claim->owner().process_created,
                claim->owner().store.owner_sid, "WinSta0", "Default"}; return true;
        };
        const bool recovered = claim && claim->recover_wallpaper_baselines(*f.security, now, api, desktop, &f.error);
        const auto sessions = f.request.journal->sessions();
        const auto claimant = claim ? std::find_if(sessions.begin(), sessions.end(), [&](const auto& session) {
            return session.context == claim->owner();
        }) : sessions.end();
        const bool unknown_restore = claimant != sessions.end() && std::any_of(claimant->resources.begin(), claimant->resources.end(),
            [](const auto& resource) {
                if (resource.prepared.size() < 4 || !std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CWO1")) return false;
                WallpaperIntent intent;
                return resource.effect_pending && decode_control_cleanup_wallpaper_intent(resource.effect_intent, intent, nullptr) &&
                    intent.api == WallpaperApi::Restore;
            });
        const bool reconciled = f.request.journal->reconcile(&f.error);
        const bool retried = claim && claim->recover_wallpaper_baselines(*f.security, now, api, desktop, &f.error);
        const auto before_finalize = f.request.journal->sequence();
        const bool finalized = claim && claim->finalize(*f.security, now, &f.error);
        check(!recovered && reconciled && !retried && calls == std::vector<WallpaperApi>{WallpaperApi::QueryCurrent, WallpaperApi::Restore} &&
            unknown_restore && !finalized &&
            f.request.journal->sequence() == before_finalize,
            "lost successor setter result remains pending across replay and retry without repeating the setter");
    }
    {
        AdjudicationFixture f;
        if (!f.ready_wallpaper_baseline()) { check(false, "unknown successor query fixture opens"); return; }
        auto grant = f.grant("wallpaper-baseline-unknown-query");
        auto claim = grant ? f.request.journal->claim_adjudication(*f.security, grant, now, &f.error) : nullptr;
        std::vector<WallpaperApi> calls;
        WallpaperApiProvider api = [&](const WallpaperIntent& intent) -> WallpaperApiReturn {
            calls.push_back(intent.api); throw std::runtime_error("synthetic lost query result");
        };
        WallpaperDesktopProvider desktop = [&](WallpaperDesktopContext& out, std::string*) {
            if (!claim) return false;
            out = {claim->owner().process_id, claim->owner().os_session_id, claim->owner().process_created,
                claim->owner().store.owner_sid, "WinSta0", "Default"}; return true;
        };
        const bool recovered = claim && claim->recover_wallpaper_baselines(*f.security, now, api, desktop, &f.error);
        const bool reconciled = f.request.journal->reconcile(&f.error);
        const bool retried = claim && claim->recover_wallpaper_baselines(*f.security, now, api, desktop, &f.error);
        const auto before_finalize = f.request.journal->sequence();
        const bool finalized = claim && claim->finalize(*f.security, now, &f.error);
        check(!recovered && reconciled && !retried && calls == std::vector<WallpaperApi>{WallpaperApi::QueryCurrent} && !finalized &&
            f.request.journal->sequence() == before_finalize,
            "unknown successor query remains pending across replay and is not treated as a restored baseline");
    }
    {
        AdjudicationFixture f;
        if (!f.ready_wallpaper_baseline()) { check(false, "Wallpaper identity mismatch fixture opens"); return; }
        auto grant = f.grant("wallpaper-baseline-identity-mismatch");
        auto claim = grant ? f.request.journal->claim_adjudication(*f.security, grant, now, &f.error) : nullptr;
        unsigned api_calls = 0, desktop_calls = 0;
        WallpaperApiProvider api = [&](const WallpaperIntent&) { ++api_calls; return WallpaperApiReturn{1, 0, {}}; };
        WallpaperDesktopProvider desktop = [&](WallpaperDesktopContext& out, std::string*) {
            if (!claim) return false;
            out = {claim->owner().process_id, claim->owner().os_session_id, claim->owner().process_created,
                claim->owner().store.owner_sid, "WinSta0", "OtherDesktop"};
            ++desktop_calls; return true;
        };
        const auto before = f.request.journal->sequence();
        const bool recovered = claim && claim->recover_wallpaper_baselines(*f.security, now, api, desktop, &f.error);
        const bool finalized = claim && claim->finalize(*f.security, now, &f.error);
        check(!recovered && !finalized && api_calls == 0 && desktop_calls == 1 &&
            f.request.journal->sequence() == before,
            "successor refuses a mismatched interactive desktop before persisting or invoking any wallpaper API");
    }
    {
        AdjudicationFixture f;
        if (!f.ready_wallpaper_baseline(2)) { check(false, "Capture-only Wallpaper source fixture opens"); return; }
        auto grant = f.grant("wallpaper-baseline-capture-only");
        auto claim = grant ? f.request.journal->claim_adjudication(*f.security, grant, now, &f.error) : nullptr;
        unsigned api_calls = 0, desktop_calls = 0;
        WallpaperApiProvider api = [&](const WallpaperIntent&) { ++api_calls; return WallpaperApiReturn{1, 0, {}}; };
        WallpaperDesktopProvider desktop = [&](WallpaperDesktopContext&, std::string*) { ++desktop_calls; return false; };
        const bool recovered = claim && claim->recover_wallpaper_baselines(*f.security, now, api, desktop, &f.error);
        const bool finalized = recovered && claim->finalize(*f.security, now, &f.error);
        const bool replayed = finalized && f.request.journal->reconcile(&f.error);
        const auto sessions = f.request.journal->sessions();
        const auto original = std::find_if(sessions.begin(), sessions.end(), [](const auto& session) {
            return session.context.session_id == std::string(32, '2');
        });
        check(replayed && api_calls == 0 && desktop_calls == 0 && original != sessions.end() && original->verified(),
            "Capture with no submitted Remove closes from producer exit proof without querying or changing the desktop");
    }
    {
        AdjudicationFixture f;
        if (!f.ready_wallpaper_baseline()) { check(false, "coordinator Wallpaper source fixture opens"); return; }
        std::mutex api_mutex;
        std::wstring live;
        std::vector<WallpaperApi> calls;
        std::shared_ptr<ControlCleanupAdjudicationClaim> claim;
        WallpaperApiProvider api = [&](const WallpaperIntent& intent) {
            std::lock_guard guard(api_mutex);
            calls.push_back(intent.api);
            if (intent.api == WallpaperApi::Restore) { live = intent.target; return WallpaperApiReturn{1, 0, {}}; }
            return WallpaperApiReturn{1, 0, live};
        };
        WallpaperDesktopProvider desktop = [&](WallpaperDesktopContext& out, std::string*) {
            if (!claim) return false;
            out = {claim->owner().process_id, claim->owner().os_session_id, claim->owner().process_created,
                claim->owner().store.owner_sid, "WinSta0", "Default"};
            return true;
        };
        ControlCleanupCoordinator coordinator(f.request.journal, api, desktop);
        auto h = f.ticket(f.request, "wallpaper-baseline-coordinator-retry");
        const auto original = f.request.producers->lineage()->original().context.session_id;
        claim = coordinator.adjudicate(original, h.value, "127.0.0.1:49329", h.ticket, *f.security, now, &f.error);
        std::string recovery_error;
        const auto tree = claim ? coordinator.recover_file_tree(claim, f.security, [] { return now; }, &recovery_error) : nullptr;
        const auto sources = claim ? coordinator.recover_file_sources(claim, f.security, [] { return now; }, &recovery_error) : nullptr;
        if (tree && sources) coordinator.retry();
        const auto sessions = f.request.journal->sessions();
        const bool finalized = claim && !claim->current(*f.security, now, nullptr) && sessions.size() == 2 &&
            std::all_of(sessions.begin(), sessions.end(), [](const auto& session) { return session.ended && session.verified(); });
        std::vector<WallpaperApi> observed_calls;
        std::wstring observed_live;
        {
            std::lock_guard guard(api_mutex);
            observed_calls = calls; observed_live = live;
        }
        check(tree && sources && tree->status().complete && sources->status().complete && finalized &&
            observed_live == baseline && observed_calls == std::vector<WallpaperApi>{WallpaperApi::QueryCurrent,
                WallpaperApi::Restore, WallpaperApi::QueryCurrent},
            "coordinator retries Wallpaper baseline recovery with injected APIs before atomic finalization");
    }
    for (const auto& scenario : {std::pair{0u, WallpaperApi::QueryCurrent},
            std::pair{1u, WallpaperApi::Restore}, std::pair{3u, WallpaperApi::QueryCurrent}}) {
        AdjudicationFixture f;
        if (!f.ready_wallpaper_baseline()) { check(false, "multi-successor Wallpaper source fixture opens"); continue; }
        const auto root = f.request.producers->lineage()->original().context.session_id;
        const auto initial_sessions = f.request.journal->sessions();
        const auto initial_root = std::find_if(initial_sessions.begin(), initial_sessions.end(), [&](const auto& session) {
            return session.context.session_id == root;
        });
        const auto initial_source = initial_root == initial_sessions.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
            std::find_if(initial_root->resources.begin(), initial_root->resources.end(), [](const auto& resource) { return resource.id == 204; });
        if (initial_root == initial_sessions.end() || initial_source == initial_root->resources.end()) {
            check(false, "multi-successor Wallpaper baseline source resource is captured"); continue;
        }
        const auto source_snapshot = *initial_source;
        const auto run_successor = [&](unsigned mode) {
            f.request.journal.reset(); f.request.producers.reset(); f.security.reset(); f.policy.reset();
            Process child;
            const auto args = L"--produce-wallpaper-baseline-successor \"" + f.scratch.base.wstring() + L"\" " + std::to_wstring(mode);
            if (!child.launch(args)) { std::printf("Wallpaper successor mode %u failed to launch\n", mode); return false; }
            if (WaitForSingleObject(child.value.hProcess, 20000) != WAIT_OBJECT_0) {
                std::printf("Wallpaper successor mode %u timed out\n", mode); return false;
            }
            DWORD code = 99;
            const bool exited = GetExitCodeProcess(child.value.hProcess, &code) != 0;
            if (!f.source()) {
                std::printf("Wallpaper successor mode %u source reopen failed: %s\n", mode, f.error.c_str()); return false;
            }
            if (!exited || code) {
                const auto sessions = f.request.journal->sessions();
                std::printf("Wallpaper successor mode %u exited=%d code=%lu sessions=%zu\n",
                    mode, exited, code, sessions.size());
                for (const auto& session : sessions) for (const auto& resource : session.resources) {
                    if (resource.prepared.size() < 4) continue;
                    if (std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CWO1") ||
                        std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CWP3") ||
                        std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CJR1")) {
                        std::printf("  session=%s id=%llu tag=%.*s disposition=%u pending=%d result=%zu\n",
                            session.context.session_id.c_str(), static_cast<unsigned long long>(resource.id),
                            4, resource.prepared.data(), static_cast<unsigned>(resource.disposition),
                            resource.effect_pending, resource.effect_result.size());
                    }
                }
                return false;
            }
            return true;
        };
        if (!run_successor(scenario.first)) {
            std::printf("first Wallpaper successor mode %u: %s\n", scenario.first, f.error.c_str());
            check(false, "first Wallpaper successor exits with its unknown API result durably pending"); continue;
        }
        std::string pending_session;
        uint64_t pending_id = 0;
        ControlCleanupResource pending_snapshot;
        bool pending_found = false;
        for (const auto& session : f.request.journal->sessions()) for (const auto& resource : session.resources) {
            if (resource.prepared.size() < 4 || !std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CWO1") ||
                !resource.effect_pending || !resource.effect_result.empty()) continue;
            WallpaperIntent intent;
            if (decode_control_cleanup_wallpaper_intent(resource.effect_intent, intent, nullptr) && intent.api == scenario.second) {
                pending_session = session.context.session_id; pending_id = resource.id; pending_snapshot = resource;
                pending_found = true; break;
            }
        }
        const auto after_first_sessions = f.request.journal->sessions();
        const auto after_first_root = std::find_if(after_first_sessions.begin(), after_first_sessions.end(), [&](const auto& session) {
            return session.context.session_id == root;
        });
        const auto after_first_source = after_first_root == after_first_sessions.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
            std::find_if(after_first_root->resources.begin(), after_first_root->resources.end(), [](const auto& resource) { return resource.id == 204; });
        if (!(pending_found && !pending_session.empty() && after_first_root != after_first_sessions.end() &&
            after_first_source != after_first_root->resources.end() && *after_first_source == source_snapshot)) {
            check(false, "first successor preserves the original baseline source and an exact unknown CWO1 operation"); continue;
        }
        if (!run_successor(2)) {
            std::printf("second Wallpaper successor: %s\n", f.error.c_str());
            check(false, "second Wallpaper successor exits without rewriting the prior unknown operation"); continue;
        }
        const auto after_second_sessions = f.request.journal->sessions();
        const auto prior_owner = std::find_if(after_second_sessions.begin(), after_second_sessions.end(), [&](const auto& session) {
            return session.context.session_id == pending_session;
        });
        const auto prior_resource = prior_owner == after_second_sessions.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
            std::find_if(prior_owner->resources.begin(), prior_owner->resources.end(), [&](const auto& resource) { return resource.id == pending_id; });
        const bool prior_unknown_unchanged = prior_owner != after_second_sessions.end() &&
            prior_resource != prior_owner->resources.end() && *prior_resource == pending_snapshot;
        const auto grant = f.grant(generate_control_cleanup_id());
        const auto claim = grant ? f.request.journal->claim_adjudication(*f.security, grant, now, &f.error) : nullptr;
        std::vector<WallpaperApi> third_calls;
        const std::wstring third_baseline = L"C:\\synthetic\\wallpaper-baseline.png";
        WallpaperApiProvider api = [&](const WallpaperIntent& intent) {
            third_calls.push_back(intent.api);
            if (intent.api == WallpaperApi::QueryCurrent) return WallpaperApiReturn{1, 0, third_baseline};
            return WallpaperApiReturn{1, 0, {}};
        };
        WallpaperDesktopProvider desktop = [&](WallpaperDesktopContext& out, std::string*) {
            if (!claim) return false;
            out = {claim->owner().process_id, claim->owner().os_session_id, claim->owner().process_created,
                claim->owner().store.owner_sid, "WinSta0", "Default"}; return true;
        };
        const auto before_third_recovery = f.request.journal->sequence();
        const bool third_recovered = claim && claim->recover_wallpaper_baselines(*f.security, now, api, desktop, &f.error);
        const bool third_recovery_did_not_mutate = f.request.journal->sequence() == before_third_recovery;
        const auto before_finalize = f.request.journal->sequence();
        const bool third_finalized = claim && claim->finalize(*f.security, now, &f.error);
        const auto after_third_sessions = f.request.journal->sessions();
        const auto final_prior_owner = std::find_if(after_third_sessions.begin(), after_third_sessions.end(), [&](const auto& session) {
            return session.context.session_id == pending_session;
        });
        const auto final_prior_resource = final_prior_owner == after_third_sessions.end() ?
            std::vector<ControlCleanupResource>::const_iterator{} :
            std::find_if(final_prior_owner->resources.begin(), final_prior_owner->resources.end(),
                [&](const auto& resource) { return resource.id == pending_id; });
        const auto final_root = std::find_if(after_third_sessions.begin(), after_third_sessions.end(), [&](const auto& session) {
            return session.context.session_id == root;
        });
        const auto final_source = final_root == after_third_sessions.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
            std::find_if(final_root->resources.begin(), final_root->resources.end(), [](const auto& resource) { return resource.id == 204; });
        const bool source_unchanged = final_root != after_third_sessions.end() && final_source != final_root->resources.end() &&
            *final_source == source_snapshot;
        const bool third_attempt_pending = final_prior_owner != after_third_sessions.end() &&
            final_prior_resource != final_prior_owner->resources.end() && *final_prior_resource == pending_snapshot;
        const auto third_owner = claim ? std::find_if(after_third_sessions.begin(), after_third_sessions.end(),
            [&](const auto& session) { return session.context == claim->owner(); }) : after_third_sessions.end();
        const auto third_baseline_participant = third_owner == after_third_sessions.end() ?
            std::vector<ControlCleanupResource>::const_iterator{} :
            std::find_if(third_owner->resources.begin(), third_owner->resources.end(), [&](const auto& resource) {
                return resource.id == ControlCleanupAdjudicationClaim::participant_resource_id(root, 204, 18);
            });
        const auto third_baseline_certificate = third_owner == after_third_sessions.end() ?
            std::vector<ControlCleanupResource>::const_iterator{} :
            std::find_if(third_owner->resources.begin(), third_owner->resources.end(), [&](const auto& resource) {
                return resource.id == ControlCleanupAdjudicationClaim::participant_resource_id(root, 204, 13);
            });
        const bool no_baseline_terminal = third_owner != after_third_sessions.end() &&
            third_baseline_participant == third_owner->resources.end() &&
            third_baseline_certificate == third_owner->resources.end();
        const auto third_restore_calls = std::count(third_calls.begin(), third_calls.end(), WallpaperApi::Restore);
        const bool third_sequence_stable = f.request.journal->sequence() == before_finalize;
        if (!(claim && claim->lineage().sessions().size() >= 3 && prior_unknown_unchanged && third_attempt_pending &&
            !third_finalized && claim->current(*f.security, now, nullptr) && source_unchanged && third_sequence_stable &&
            third_recovery_did_not_mutate && !third_recovered && third_restore_calls == 0 && no_baseline_terminal)) {
            std::printf("Wallpaper multi-successor mode %u: claim=%d lineage=%zu prior=%d pending=%d recovered=%d finalized=%d current=%d source=%d stable=%d recovery_stable=%d no_terminal=%d calls=",
                scenario.first, bool(claim), claim ? claim->lineage().sessions().size() : 0, prior_unknown_unchanged,
                third_attempt_pending, third_recovered, third_finalized,
                claim && claim->current(*f.security, now, nullptr), source_unchanged, third_sequence_stable,
                third_recovery_did_not_mutate, no_baseline_terminal);
            for (const auto operation : third_calls) std::printf("%u,", static_cast<unsigned>(operation));
            std::printf(" restore_calls=%lld error=%s\n", static_cast<long long>(third_restore_calls), f.error.c_str());
        }
        check(claim && claim->lineage().sessions().size() >= 3 && prior_unknown_unchanged && third_attempt_pending &&
            !third_finalized && claim->current(*f.security, now, nullptr) && source_unchanged &&
            third_sequence_stable && third_recovery_did_not_mutate && !third_recovered &&
            third_restore_calls == 0 && no_baseline_terminal,
            scenario.first == 0 ?
                "unknown initial query stays pending through two exited successors and blocks transaction finalization" :
            scenario.first == 1 ?
                "unknown restore stays pending through two exited successors and cannot be replayed or finalized" :
                "unknown post-restore verification query prevents terminal proof and is never used to replay Restore");
    }
}
bool produce_adjudication_complete_multiple_tree(const std::filesystem::path& base, bool unknown_input = false) {
    AdjudicationFixture f(base);
    if (!f.ready_multiple_final_receivers()) { std::printf("predecessor receiver tree source: %s\n", f.error.c_str()); return false; }
    if (unknown_input && !f.request.journal->effect_intent(
        f.request.producers->lineage()->original().context.session_id, 2, 1, {'C','I','N','1'}, &f.error)) {
        std::printf("predecessor unknown Input setup: %s\n", f.error.c_str()); return false;
    }
    if (unknown_input) {
        f.request.journal.reset();
        if (!f.source()) { std::printf("predecessor unknown Input lineage refresh: %s\n", f.error.c_str()); return false; }
    }
    const auto claim = f.request.journal->claim_adjudication(*f.security, f.grant("predecessor-complete-receiver-tree"), now, &f.error);
    std::string tree_error;
    const auto tree = claim ? ControlCleanupFileTreeRecovery::allocate(claim, f.security, [] { return now; }, &tree_error) : nullptr;
    if (!tree || !tree->reconcile(&tree_error) || !tree->status().complete) {
        std::printf("predecessor receiver tree reconciliation: %s\n", tree_error.c_str()); return false;
    }
    ExitProcess(0);
}
bool produce_adjudication_scoped_barriers(const std::filesystem::path& base) {
    chast_test_receive::Fixture f({}, base / "producer");
    std::string error;
    auto pending = f.receive(payload, 79, {}, {}, {}, true, true);
    FileReceiveCheckpoint checkpoint;
    const size_t prefix = payload.size() / 2;
    if (!pending || !pending->receiver || !pending->receiver->checkpoint(checkpoint, &error) ||
        !pending->receiver->write(reinterpret_cast<const uint8_t*>(payload.data()), prefix, &error)) {
        std::printf("scoped barrier receiver setup: %s\n", error.c_str()); return false;
    }
    // This second list has its own barrier and empty root. The first list's
    // receiver remains unresolved when the producer exits; recovery must
    // terminalize the second barrier from its own exact membership.
    auto second_life = std::make_shared<chast_test_receive::Life>();
    std::shared_ptr<ControlCleanupBarrierJournal> second_barrier;
    if (!f.admission->prepare_cleanup_barrier(ControlCleanupResourceKind::ClipboardStaging, 88,
        [second_life] {
            const bool complete = second_life->retired && second_life->publication_closed;
            return CleanupBarrierProof{second_life->retired, complete, Bytes{'O','R','D','2'}};
        }, second_barrier, &error)) {
        std::printf("scoped barrier prepare: %s\n", error.c_str()); return false;
    }
    DirectoryObserver root_observer;
    std::shared_ptr<ControlCleanupDirectoryJournal> second_root_record;
    if (!f.admission->prepare_directory(ControlCleanupResourceKind::ClipboardStaging,
        root_observer, second_root_record, &error, {}, second_barrier)) {
        std::printf("scoped barrier root prepare: %s\n", error.c_str()); return false;
    }
    auto second_root = create_observed_directory(f.resources, std::move(root_observer), &error);
    if (!second_root || !f.admission->accept_directory(second_root_record, second_root, &error)) {
        std::printf("scoped barrier root create: %s\n", error.c_str()); return false;
    }
    DirectoryObserver sub_observer;
    std::shared_ptr<ControlCleanupDirectoryJournal> second_sub_record;
    if (!f.admission->prepare_directory(ControlCleanupResourceKind::ClipboardStaging,
        sub_observer, second_sub_record, &error, second_root_record, second_barrier, L"Documents")) {
        std::printf("scoped barrier subdirectory prepare: %s\n", error.c_str()); return false;
    }
    auto second_sub = create_observed_child_directory(std::move(sub_observer), &error);
    if (!second_sub || !f.admission->accept_directory(second_sub_record, second_sub, &error)) {
        std::printf("scoped barrier subdirectory create: %s\n", error.c_str()); return false;
    }
    ExitProcess(0);
}
bool produce_adjudication_bad_logical_participant(const std::filesystem::path& base, uint8_t role, bool bad_preparation) {
    AdjudicationFixture f(base);
    if (!f.ready_multiple_final_receivers()) { std::printf("logical participant source: %s\n", f.error.c_str()); return false; }
    const auto& lineage = *f.request.producers->lineage();
    const auto source = std::find_if(lineage.original().resources.begin(), lineage.original().resources.end(), [role](const auto& resource) {
        if (resource.kind != ControlCleanupResourceKind::ClipboardStaging || resource.prepared.size() < 4) return false;
        const char* tag = role == 3 ? "CRP2" : "CBP1";
        return std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, tag);
    });
    if (source == lineage.original().resources.end()) return false;
    auto source_history = f.request.journal->resource_history(lineage.original().context.session_id, source->id, &f.error);
    if (!source_history) return false;
    const auto claim = f.request.journal->claim_adjudication(*f.security,
        f.grant("bad-logical-participant-" + std::to_string(role)), now, &f.error);
    const auto participant = ControlCleanupAdjudicationClaim::participant_resource_id(
        lineage.original().context.session_id, source->id, role);
    auto preparation = adjudication_logical_preparation(*source_history, participant, role, role == 3 ? "CTR2" : "CBT2");
    if (bad_preparation) preparation = {'C','B','A','D',role};
    const auto terminal = bad_preparation ? Bytes{'C','B','A','D','-','t','e','r','m','i','n','a','l'} :
        adjudication_invalid_exit_terminal(f.request, lineage.original(), *source, role, &f.error);
    if (!claim || !f.request.journal->prepare_with_cleanup(claim->owner().session_id, participant,
        ControlCleanupResourceKind::ClipboardStaging, preparation, 16, &f.error) || terminal.empty() ||
        !f.request.journal->retire(claim->owner().session_id, participant, &f.error) ||
        !f.request.journal->verify(claim->owner().session_id, participant, terminal, &f.error)) {
        std::printf("logical participant predecessor setup: %s\n", f.error.c_str()); return false;
    }
    ExitProcess(0);
}
bool produce_adjudication(const std::filesystem::path& base, unsigned mode) {
    bool armed = false; ControlCleanupJournalOptions options;
    options.write_checkpoint = [&](auto point) { if (armed && point == ControlCleanupWritePoint::Published) { armed = false; return false; } return true; };
    AdjudicationFixture f(base); if (!f.ready(0, options)) return false;
    const auto grant = f.grant("actual-adjudicator-exit"); if (!grant) return false;
    armed = mode == 1;
    const auto claim = f.request.journal->claim_adjudication(*f.security, grant, now, &f.error);
    if (mode == 1 ? bool(claim) || !f.request.journal->requires_reopen() : !claim || !claim->current(*f.security, now, &f.error)) return false;
    if (mode == 2) {
        std::string tree_error;
        const auto tree = ControlCleanupFileTreeRecovery::allocate(
            claim, f.security, [] { return now; }, &tree_error);
        if (!tree || tree->reconcile(&tree_error)) return false;
        const auto state = tree->status();
        if (state.native_participants == 0 || state.cleaned < state.native_participants || state.pending == 0) return false;
    }
    ExitProcess(0);
}
void adjudication_authority() {
    AdjudicationFixture f; if (!f.ready()) { check(false, "adjudication actual source opens"); return; }
    auto& journal = *f.request.journal; const auto sequence = journal.sequence(); const auto head = journal.head();
    auto grant = f.grant("adjudication-current");
    check(grant && f.security->cleanup_adjudication_current(*grant, now, &f.error) && grant->lineage().pending_effects() >= 11 &&
        journal.sequence() == sequence && journal.head() == head, "fresh signed role/possession/local admission binds the complete unknown source without mutation");
    if (!grant) return;
    auto actual_ticket = f.ticket(f.request, "adjudication-current"); const Bytes client_nonce(actual_ticket.value.nonce.begin(), actual_ticket.value.nonce.end());
    const auto message = access_ticket_proof_message(f.request.owner.store.host_id, f.request.owner.store.host_fingerprint,
        actual_ticket.ticket.host_nonce, client_nonce, actual_ticket.ticket.signed_ticket);
    check(std::search(grant->evidence().begin(), grant->evidence().end(), message.begin(), message.end()) != grant->evidence().end() &&
        std::search(grant->evidence().begin(), grant->evidence().end(), actual_ticket.ticket.proof.begin(), actual_ticket.ticket.proof.end()) != grant->evidence().end(),
        "durable grant evidence retains the exact actually verified possession message and client signature");
    HostSecurity foreign(f.security->config());
    check(!foreign.cleanup_adjudication_current(*grant, now, &f.error) && !f.security->cleanup_adjudication_current(*grant, grant->expires_at(), &f.error),
        "identical foreign security instances and exact expiry cannot adopt adjudication authority");
    check(!f.grant("adjudication-current"), "consumed adjudication ticket cannot mint another grant");
    for (unsigned n = 0; n != 7; ++n) {
        auto r = f.request; auto h = f.ticket(r, "adjudication-invalid-" + std::to_string(n));
        if (n == 0) r.owner.subject = "bob";
        if (n == 1) ++r.owner.process_created;
        if (n == 2) r.owner.session_id = r.producers->lineage()->original().context.session_id;
        if (n == 3) r.owner.revision.fill(8);
        if (n == 4) ++r.owner.policy_serial;
        if (n == 5) h.ticket.proof[0] ^= 1;
        if (n == 6) r.producers.reset();
        check(!f.security->authorize_cleanup_adjudication(r, h.value, "127.0.0.1:49301", now, &h.ticket, &f.error) && !f.error.empty(),
            "changed account/process/session/revision/serial/possession or absent complete exits cannot mint adjudication authority");
    }
    for (unsigned n = 0; n != 3; ++n) {
        auto h = f.ticket(f.request, "adjudication-capabilities-" + std::to_string(n), n == 1 ? kPermissionFileTransfer : n == 2 ? kPermissionClipboard : permissions, n == 0);
        check(!f.security->authorize_cleanup_adjudication(f.request, h.value, "127.0.0.1:49302", now, &h.ticket, &f.error),
            "legacy and incomplete clipboard/file capabilities cannot admit the transaction adjudicator");
    }
    auto cfg = f.security->config(); cfg.mode = HostAuthMode::Click; HostSecurity clicked(cfg); auto h = f.ticket(f.request, "adjudication-click");
    check(!clicked.authorize_cleanup_adjudication(f.request, h.value, "127.0.0.1:49303", now, &h.ticket, &f.error), "approval-needed local admission cannot mint unattended adjudication authority");
    f.security->set_default_permissions(kPermissionFileTransfer);
    check(!f.security->cleanup_adjudication_current(*grant, now, &f.error), "current local capability narrowing revokes the adjudication grant");
    f.security->set_default_permissions(permissions);
    f.policy->value.scopes.front().revision.fill(10); ++f.policy->value.serial; f.policy->write();
    check(!f.security->cleanup_adjudication_current(*grant, now, &f.error) && journal.head() == head,
        "actual signed role revision changes invalidate adjudication without changing unknown original effects");
}
void adjudication_worker_coordinator_entry() {
    AdjudicationFixture f; if (!f.ready(2)) { check(false, "worker coordinator adjudication source opens"); return; }
    ControlCleanupCoordinator coordinator(f.request.journal);
    auto h = f.ticket(f.request, "worker-coordinator-adjudication");
    const auto original = f.request.producers->lineage()->original().context.session_id;
    const auto before = f.request.journal->sequence();
    const auto claim = coordinator.adjudicate(original, h.value, "127.0.0.1:49320",
        h.ticket, *f.security, now, &f.error);
    check(claim && claim->current(*f.security, now, &f.error) &&
        f.request.journal->sequence() == before + 1 &&
        claim->owner().process_id == GetCurrentProcessId() &&
        claim->lineage().sessions().size() == 2 &&
        claim->lineage().pending_effects() == f.request.producers->lineage()->pending_effects(),
        "worker coordinator reopens the complete source, observes every departed producer, authorizes the current ticket and publishes one retained atomic claim");
    if (!claim) { std::printf("worker coordinator adjudication: %s\n", f.error.c_str()); return; }
    const auto sequence = f.request.journal->sequence();
    auto replay = f.ticket(f.request, "worker-coordinator-adjudication-replay");
    check(!coordinator.adjudicate(original, replay.value, "127.0.0.1:49321",
        replay.ticket, *f.security, now, &f.error) && f.request.journal->sequence() == sequence,
        "the live adjudicator is observed as a participant and prevents a second overlapping claim");
}
void adjudication_worker_coordinator_finalizes_complete_lineage() {
    AdjudicationFixture f;
    if (!f.ready_unended_verified_lineage()) {
        check(false, "unended but fully verified producer lineage reconstructs for coordinator finalization"); return;
    }
    ControlCleanupCoordinator coordinator(f.request.journal);
    auto h = f.ticket(f.request, "worker-coordinator-finalizes-complete-lineage");
    const auto original = f.request.producers->lineage()->original().context.session_id;
    const auto claim = coordinator.adjudicate(original, h.value, "127.0.0.1:49323",
        h.ticket, *f.security, now, &f.error);
    const auto before_finalize = f.request.journal->sequence();
    std::string recovery_error;
    const auto tree = claim ? coordinator.recover_file_tree(claim, f.security, [] { return now; }, &recovery_error) : nullptr;
    const auto sources = claim ? coordinator.recover_file_sources(claim, f.security, [] { return now; }, &recovery_error) : nullptr;
    if (tree && sources) coordinator.retry();
    const auto sessions = f.request.journal->sessions();
    const auto claimant = claim ? std::find_if(sessions.begin(), sessions.end(), [&](const auto& session) {
        return session.context == claim->owner();
    }) : sessions.end();
    check(claim && tree && sources && tree->status().complete && sources->status().complete &&
        f.request.journal->sequence() == before_finalize + 1 && sessions.size() == 2 &&
        std::all_of(sessions.begin(), sessions.end(), [](const auto& session) { return session.ended && session.verified(); }) &&
        claimant != sessions.end() && !claim->current(*f.security, now, nullptr),
        "coordinator publishes the root finalization only after both recovery stages complete");
    if (!claim || !tree || !sources || claimant == sessions.end())
        std::printf("coordinator finalization: %s %s\n", f.error.c_str(), recovery_error.c_str());
}
void adjudication_receipts_across_policy_change() {
    for (const bool change_revision : {false, true}) {
        AdjudicationFixture f;
        if (!f.ready_unended_verified_lineage()) {
            check(false, "verified source reconstructs for cross-policy receipt recovery"); continue;
        }
        f.request.owner.policy_serial = 18;
        f.policy->value.serial = 18;
        if (change_revision) {
            f.request.owner.revision.fill(10);
            f.policy->value.scopes.front().revision.fill(10);
        }
        f.policy->write();
        const auto root = f.request.producers->lineage()->original().context.session_id;
        const auto spool = f.scratch.base / "receipts";
        if (!harden_machine_state_directory(spool.wstring(), &f.error)) {
            check(false, "cross-policy receipt spool is protected"); continue;
        }
        const auto inspect = [&](ControlCleanupCoordinator& coordinator, bool complete) {
            const auto sequence = f.request.journal->sequence();
            const auto head = f.request.journal->head();
            const auto receipts = coordinator.control_role_receipts(std::string(32, 'f'));
            const auto original = std::find_if(receipts.begin(), receipts.end(), [](const auto& receipt) {
                return receipt.policy_serial == 17;
            });
            const auto successor = std::find_if(receipts.begin(), receipts.end(), [](const auto& receipt) {
                return receipt.policy_serial == 18;
            });
            check(receipts.size() == 2 && original != receipts.end() && successor != receipts.end() &&
                original->state == (complete ? "complete" : "applied") && original->resources.size() == 1 &&
                original->resources.front().session == root && original->resources.front().id == 1 &&
                original->resources.front().state == "verified" &&
                successor->state == (complete ? "complete" : "applied") && successor->resources.size() == 1 &&
                successor->resources.front().state == (complete ? "verified" : "pending") &&
                (original->revision != successor->revision) == change_revision,
                complete ? "both policy receipts become complete only after transaction finalization" :
                    "verified old-policy resources remain applied while the new-policy transaction is unfinished");
            std::vector<std::string> canonical;
            for (const auto& receipt : receipts) {
                std::string encoded, digest, error;
                const bool valid = encode_control_role_receipt(receipt, &encoded, &digest, &error);
                check(valid, "every policy receipt satisfies the canonical wire contract");
                if (!valid) std::printf("cross-policy receipt encoding: %s\n", error.c_str());
                canonical.push_back(std::move(encoded));
            }
            std::string error;
            const bool published = publish_control_role_receipts(spool.wstring(), receipts, &error);
            check(published, "old-policy receipt does not block publishing the successor receipt");
            if (!published) std::printf("cross-policy receipt publication: %s\n", error.c_str());
            for (const auto& receipt : receipts) {
                std::string encoded, digest;
                if (!encode_control_role_receipt(receipt, &encoded, &digest, &error)) continue;
                std::ifstream input(spool / (digest + ".json"), std::ios::binary);
                const std::string stored((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
                check(input.is_open() && stored == encoded, "each published receipt retains its exact canonical bytes");
            }
            check(f.request.journal->sequence() == sequence && f.request.journal->head() == head,
                "receipt observation and publication do not rewrite source journal evidence");
            return canonical;
        };
        std::vector<std::string> finalized_receipts;
        {
            ControlCleanupCoordinator coordinator(f.request.journal);
            auto h = f.ticket(f.request, "cross-policy-receipt");
            const auto claim = coordinator.adjudicate(root, h.value, "127.0.0.1:49325",
                h.ticket, *f.security, now, &f.error);
            if (!claim) {
                check(false, "current policy admits recovery of the earlier policy transaction");
                std::printf("cross-policy receipt claim: %s\n", f.error.c_str()); continue;
            }
            const auto before = inspect(coordinator, false);
            const bool replayed = f.request.journal->reconcile(&f.error);
            ControlCleanupCoordinator replay(f.request.journal);
            check(replayed && inspect(replay, false) == before,
                "journal replay preserves unfinished cross-policy receipts and idempotent publication");
            const auto tree = coordinator.recover_file_tree(claim, f.security, [] { return now; }, &f.error);
            const auto sources = coordinator.recover_file_sources(claim, f.security, [] { return now; }, &f.error);
            if (tree && sources) coordinator.retry();
            const auto sessions = f.request.journal->sessions();
            check(tree && sources && sessions.size() == 2 &&
                std::all_of(sessions.begin(), sessions.end(), [](const auto& session) { return session.ended && session.verified(); }),
                "cross-policy transaction finalizes only after both recovery stages complete");
            finalized_receipts = inspect(coordinator, true);
        }
        const auto store = f.request.owner.store;
        f.request.journal.reset();
        f.request.journal = ControlCleanupJournal::open((f.scratch.base / "producer" / "journal").wstring(), store, &f.error);
        if (!f.request.journal) { check(false, "finalized cross-policy journal reopens"); continue; }
        ControlCleanupCoordinator reopened(f.request.journal);
        check(inspect(reopened, true) == finalized_receipts,
            "both complete policy receipts survive journal close and reopen unchanged");
    }
}
void adjudication_never_submitted_and_unknown_effects(const std::vector<int>& cases = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21}) {
    for (const int unknown_effect : cases) {
        const bool unknown_input = unknown_effect == 1;
        AdjudicationFixture f;
        if (!f.ready_never_submitted(unknown_effect)) {
            if (unknown_effect == 6 && f.error == "Wallpaper shared-baseline inventory contains an undecodable CWS1 reference") {
                check(true, "an undecodable CWS1 anywhere in the shared-baseline inventory blocks dependency claims");
                continue;
            }
            std::printf("never-submitted case %d setup failed: %s\n", unknown_effect, f.error.c_str());
            check(false, "never-submitted source and exact departed producer evidence reconstruct"); continue;
        }
        std::shared_ptr<ControlCleanupAdjudicationClaim> wallpaper_claim;
        unsigned wallpaper_api_calls = 0;
        WallpaperApiProvider wallpaper_api = [&](const WallpaperIntent&) {
            ++wallpaper_api_calls; return WallpaperApiReturn{1, 0, {}};
        };
        WallpaperDesktopProvider wallpaper_desktop = [&](WallpaperDesktopContext& desktop, std::string*) {
            if (!wallpaper_claim) return false;
            const auto& owner = wallpaper_claim->owner();
            desktop = {owner.process_id, owner.os_session_id, owner.process_created,
                owner.store.owner_sid, "WinSta0", "Default"};
            return true;
        };
        ControlCleanupCoordinator coordinator(f.request.journal, wallpaper_api, wallpaper_desktop);
        auto h = f.ticket(f.request, unknown_input ? "unknown-input-effect" :
            unknown_effect == 2 ? "unknown-application-effects" :
            unknown_effect >= 7 ? "unsubmitted-native-preparations" : "never-submitted-effects");
        const auto root = f.request.producers->lineage()->original().context.session_id;
        auto claim = coordinator.adjudicate(root, h.value, "127.0.0.1:49324", h.ticket, *f.security, now, &f.error);
        wallpaper_claim = claim;
        std::string recovery_error;
        const auto tree = claim ? coordinator.recover_file_tree(claim, f.security, [] { return now; }, &recovery_error) : nullptr;
        const auto sources = claim ? coordinator.recover_file_sources(claim, f.security, [] { return now; }, &recovery_error) : nullptr;
        bool unknown_release_baseline_recovery = unknown_effect != 18 && unknown_effect != 19;
        std::string unknown_release_recovery_error;
        if ((unknown_effect == 18 || unknown_effect == 19) && claim)
            unknown_release_baseline_recovery = claim->recover_wallpaper_baselines(
                *f.security, now, wallpaper_api, wallpaper_desktop, &unknown_release_recovery_error);
        if (tree && sources) coordinator.retry();
        const bool replayed = f.request.journal->reconcile(&recovery_error);
        const auto sessions = f.request.journal->sessions();
        const auto original = std::find_if(sessions.begin(), sessions.end(), [&](const auto& session) { return session.context.session_id == root; });
        const auto claimant = claim ? std::find_if(sessions.begin(), sessions.end(), [&](const auto& session) {
            return session.context == claim->owner();
        }) : sessions.end();
        const auto input_effect = original == sessions.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
            std::find_if(original->resources.begin(), original->resources.end(), [](const auto& resource) { return resource.id == 3; });
        const auto receipts = coordinator.control_role_receipts(std::string(32, 'f'));
        const auto receipt = std::find_if(receipts.begin(), receipts.end(), [](const auto& item) {
            return item.subject == "alice" && item.policy_serial == 17;
        });
        if (unknown_effect == 0) {
            const size_t never_submitted = claimant == sessions.end() ? 0 : std::count_if(claimant->resources.begin(), claimant->resources.end(), [](const auto& resource) {
                return resource.prepared.size() >= 4 && std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CNP1") &&
                    resource.disposition == ControlCleanupDisposition::Verified && resource.retirement_evidence.size() == 36 &&
                    std::equal(resource.retirement_evidence.begin(), resource.retirement_evidence.begin() + 4, "CNE1");
            });
            const size_t certificate_count = claimant == sessions.end() ? 0 : std::count_if(claimant->resources.begin(), claimant->resources.end(), [](const auto& resource) {
                return resource.prepared.size() >= 4 && std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CJR1") &&
                    resource.disposition == ControlCleanupDisposition::Verified;
            });
            const bool certificates = certificate_count == 14;
            const bool no_native_participants = claimant != sessions.end() && std::none_of(
                claimant->resources.begin(), claimant->resources.end(), [&](const auto& resource) {
                    return resource.id == ControlCleanupAdjudicationClaim::participant_resource_id(root, 200, 15) ||
                        resource.id == ControlCleanupAdjudicationClaim::participant_resource_id(root, 202, 15) ||
                        resource.id == ControlCleanupAdjudicationClaim::participant_resource_id(root, 204, 15) ||
                        resource.id == ControlCleanupAdjudicationClaim::participant_resource_id(root, 206, 15);
                });
            const bool all_finalized = std::all_of(sessions.begin(), sessions.end(), [](const auto& session) { return session.ended && session.verified(); });
            const bool receipt_complete = receipt != receipts.end() && receipt->state == "complete" &&
                std::all_of(receipt->resources.begin(), receipt->resources.end(), [](const auto& resource) { return resource.state == "verified"; });
            if (!(claim && tree && sources && tree->status().complete && sources->status().complete && replayed &&
                never_submitted == 13 && certificates && no_native_participants && all_finalized &&
                !claim->current(*f.security, now, nullptr) && receipt_complete)) {
                std::printf("zero-effect fixture diagnostics: CNP=%zu CJR=%zu no-native=%d finalized=%d receipt=%s\n",
                    never_submitted, certificate_count, no_native_participants, all_finalized,
                    receipt == receipts.end() ? "missing" : receipt->state.c_str());
            }
            check(claim && tree && sources && tree->status().complete && sources->status().complete && replayed && never_submitted == 13 && certificates &&
                no_native_participants && all_finalized && !claim->current(*f.security, now, nullptr) && receipt_complete,
                "supported CIP1/CIP2 and all CSP1 resources settle only through exact durable zero-effect proofs bound to producer exit evidence");
        } else if (unknown_input) {
            check(claim && tree && sources && tree->status().complete && sources->status().complete && replayed && original != sessions.end() &&
                input_effect != original->resources.end() && input_effect->effect_pending && input_effect->effect_sequence == 1 &&
                input_effect->effect_intent == Bytes({'C','I','N','1'}) && input_effect->effect_result.empty() &&
                claimant != sessions.end() && claim->current(*f.security, now, nullptr) &&
                receipt != receipts.end() && receipt->state == "cleanup_pending" &&
                std::any_of(receipt->resources.begin(), receipt->resources.end(), [](const auto& resource) { return resource.state == "pending"; }) &&
                std::none_of(claimant->resources.begin(), claimant->resources.end(), [](const auto& resource) {
                    return resource.prepared.size() >= 4 && std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CNP1") &&
                        resource.id == ControlCleanupAdjudicationClaim::participant_resource_id(std::string(32, '2'), 3, 15);
                }) && std::all_of(sessions.begin(), sessions.end(), [](const auto& session) { return !session.ended; }),
                "an unknown Input effect remains pending and blocks finalization despite exact producer exit evidence");
        } else if (unknown_effect == 2) {
            std::vector<uint64_t> expected_exit_only_ids;
            for (uint8_t raw = static_cast<uint8_t>(ControlCleanupResourceKind::BlockInput);
                 raw <= static_cast<uint8_t>(ControlCleanupResourceKind::Power); ++raw) {
                if (raw == static_cast<uint8_t>(ControlCleanupResourceKind::Transport)) continue;
                expected_exit_only_ids.push_back(ControlCleanupAdjudicationClaim::participant_resource_id(
                    root, 100 + raw, 15));
            }
            const auto unresolved_application_effects = original == sessions.end() ? 0 :
                std::count_if(original->resources.begin(), original->resources.end(), [](const auto& resource) {
                    return resource.id >= 102 && resource.id <= 113 && resource.id != 105 && resource.effect_pending &&
                        resource.effect_sequence == 1 && resource.effect_intent.size() == 4 &&
                        std::equal(resource.effect_intent.begin(), resource.effect_intent.begin() + 3, "CEF") &&
                        resource.effect_result.empty();
                });
            const auto pending_receipt_resources = receipt == receipts.end() ? 0 :
                std::count_if(receipt->resources.begin(), receipt->resources.end(), [&](const auto& resource) {
                    return resource.session == root && resource.id >= 102 && resource.id <= 113 &&
                        resource.id != 105 && resource.state == "pending";
                });
            const auto matching_exit_only_participants = claimant == sessions.end() ? 0 :
                std::count_if(claimant->resources.begin(), claimant->resources.end(), [&](const auto& resource) {
                    return resource.prepared.size() >= 4 && std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CNP1") &&
                        std::find(expected_exit_only_ids.begin(), expected_exit_only_ids.end(), resource.id) != expected_exit_only_ids.end();
                });
            if (unresolved_application_effects != 11 || pending_receipt_resources != 11)
                std::printf("unknown CSP1 diagnostics: source-pending=%lld receipt-pending=%lld CNP1=%lld receipt-state=%s\n",
                    static_cast<long long>(unresolved_application_effects), static_cast<long long>(pending_receipt_resources),
                    static_cast<long long>(matching_exit_only_participants), receipt == receipts.end() ? "missing" : receipt->state.c_str());
            check(claim && tree && sources && tree->status().complete && sources->status().complete && replayed && original != sessions.end() &&
                unresolved_application_effects == 11 &&
                claimant != sessions.end() && claim->current(*f.security, now, nullptr) &&
                receipt != receipts.end() && receipt->state == "cleanup_pending" &&
                pending_receipt_resources == 11 &&
                matching_exit_only_participants == 0 &&
                std::all_of(sessions.begin(), sessions.end(), [](const auto& session) { return !session.ended; }),
                "unknown effects on all 11 CSP1 application kinds remain pending, create no exit-only participant and block finalization");
        } else if (unknown_effect == 3) {
            const auto pending_power = original == sessions.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
                std::find_if(original->resources.begin(), original->resources.end(), [](const auto& resource) { return resource.id == 200; });
            const auto power_exit_participant = claimant == sessions.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
                std::find_if(claimant->resources.begin(), claimant->resources.end(), [&](const auto& resource) {
                    return resource.id == ControlCleanupAdjudicationClaim::participant_resource_id(root, 200, 15);
                });
            const auto malformed_power_participant = claimant == sessions.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
                std::find_if(claimant->resources.begin(), claimant->resources.end(), [&](const auto& resource) {
                    return resource.id == ControlCleanupAdjudicationClaim::participant_resource_id(root, 201, 15);
                });
            check(claim && tree && sources && tree->status().complete && sources->status().complete && replayed &&
                pending_power != (original == sessions.end() ? std::vector<ControlCleanupResource>::const_iterator{} : original->resources.end()) &&
                pending_power->effect_pending && pending_power->effect_sequence == 1 && pending_power->effect_result.empty() &&
                claimant != sessions.end() && claim->current(*f.security, now, nullptr) &&
                power_exit_participant == claimant->resources.end() && malformed_power_participant == claimant->resources.end() &&
                receipt != receipts.end() && receipt->state == "cleanup_pending" &&
                std::any_of(receipt->resources.begin(), receipt->resources.end(), [](const auto& resource) { return resource.id == 200 && resource.state == "pending"; }) &&
                std::all_of(sessions.begin(), sessions.end(), [](const auto& session) { return !session.ended; }),
                "a real CPL1 power request with an unknown native result remains pending and receives no zero-effect exit certificate");
        } else if (unknown_effect == 4) {
            const auto pending_block_input = original == sessions.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
                std::find_if(original->resources.begin(), original->resources.end(), [](const auto& resource) { return resource.id == 202; });
            const auto block_input_exit_participant = claimant == sessions.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
                std::find_if(claimant->resources.begin(), claimant->resources.end(), [&](const auto& resource) {
                    return resource.id == ControlCleanupAdjudicationClaim::participant_resource_id(root, 202, 15);
                });
            const auto malformed_block_input_participant = claimant == sessions.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
                std::find_if(claimant->resources.begin(), claimant->resources.end(), [&](const auto& resource) {
                    return resource.id == ControlCleanupAdjudicationClaim::participant_resource_id(root, 203, 15);
                });
            check(claim && tree && sources && tree->status().complete && sources->status().complete && replayed &&
                pending_block_input != (original == sessions.end() ? std::vector<ControlCleanupResource>::const_iterator{} : original->resources.end()) &&
                pending_block_input->effect_pending && pending_block_input->effect_sequence == 1 && pending_block_input->effect_result.empty() &&
                claimant != sessions.end() && claim->current(*f.security, now, nullptr) &&
                block_input_exit_participant == claimant->resources.end() && malformed_block_input_participant == claimant->resources.end() &&
                receipt != receipts.end() && receipt->state == "cleanup_pending" &&
                std::any_of(receipt->resources.begin(), receipt->resources.end(), [](const auto& resource) { return resource.id == 202 && resource.state == "pending"; }) &&
                std::all_of(sessions.begin(), sessions.end(), [](const auto& session) { return !session.ended; }),
                "a real CBL1 BlockInput object with an unknown native result remains pending; malformed CBL1 receives no zero-effect exit certificate");
        } else if (unknown_effect == 5) {
            const auto pending_wallpaper = original == sessions.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
                std::find_if(original->resources.begin(), original->resources.end(), [](const auto& resource) { return resource.id == 204; });
            const auto wallpaper_exit_participant = claimant == sessions.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
                std::find_if(claimant->resources.begin(), claimant->resources.end(), [&](const auto& resource) {
                    return resource.id == ControlCleanupAdjudicationClaim::participant_resource_id(root, 204, 15);
                });
            const auto malformed_wallpaper_participant = claimant == sessions.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
                std::find_if(claimant->resources.begin(), claimant->resources.end(), [&](const auto& resource) {
                    return resource.id == ControlCleanupAdjudicationClaim::participant_resource_id(root, 205, 15);
                });
            check(claim && tree && sources && tree->status().complete && sources->status().complete && replayed &&
                pending_wallpaper != (original == sessions.end() ? std::vector<ControlCleanupResource>::const_iterator{} : original->resources.end()) &&
                pending_wallpaper->effect_pending && pending_wallpaper->effect_sequence == 1 && pending_wallpaper->effect_result.empty() &&
                claimant != sessions.end() && claim->current(*f.security, now, nullptr) &&
                wallpaper_exit_participant == claimant->resources.end() && malformed_wallpaper_participant == claimant->resources.end() &&
                receipt != receipts.end() && receipt->state == "cleanup_pending" &&
                std::any_of(receipt->resources.begin(), receipt->resources.end(), [](const auto& resource) { return resource.id == 204 && resource.state == "pending"; }) &&
                std::all_of(sessions.begin(), sessions.end(), [](const auto& session) { return !session.ended; }),
                "a real CWL1 wallpaper object with an unknown native result remains pending; malformed CWL1 receives no zero-effect exit certificate");
        } else if (unknown_effect == 6) {
            const auto pending_wallpaper_lease = original == sessions.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
                std::find_if(original->resources.begin(), original->resources.end(), [](const auto& resource) { return resource.id == 206; });
            const auto wallpaper_lease_participant = claimant == sessions.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
                std::find_if(claimant->resources.begin(), claimant->resources.end(), [&](const auto& resource) {
                    return resource.id == ControlCleanupAdjudicationClaim::participant_resource_id(root, 206, 15);
                });
            const auto malformed_wallpaper_lease_participant = claimant == sessions.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
                std::find_if(claimant->resources.begin(), claimant->resources.end(), [&](const auto& resource) {
                    return resource.id == ControlCleanupAdjudicationClaim::participant_resource_id(root, 207, 15);
                });
            check(claim && tree && sources && tree->status().complete && sources->status().complete && replayed &&
                pending_wallpaper_lease != (original == sessions.end() ? std::vector<ControlCleanupResource>::const_iterator{} : original->resources.end()) &&
                pending_wallpaper_lease->effect_pending && pending_wallpaper_lease->effect_sequence == 1 && pending_wallpaper_lease->effect_result.empty() &&
                claimant != sessions.end() && claim->current(*f.security, now, nullptr) &&
                wallpaper_lease_participant == claimant->resources.end() && malformed_wallpaper_lease_participant == claimant->resources.end() &&
                receipt != receipts.end() && receipt->state == "cleanup_pending" &&
                std::any_of(receipt->resources.begin(), receipt->resources.end(), [](const auto& resource) { return resource.id == 206 && resource.state == "pending"; }) &&
                std::all_of(sessions.begin(), sessions.end(), [](const auto& session) { return !session.ended; }),
                "a real CWS1 lease with an unknown native counter result remains pending; malformed baseline binding receives no zero-effect exit certificate");
        } else if (unknown_effect == 7) {
            const auto source_resource = [&](uint64_t id) -> const ControlCleanupResource* {
                if (original == sessions.end()) return nullptr;
                const auto found = std::find_if(original->resources.begin(), original->resources.end(),
                    [&](const auto& resource) { return resource.id == id; });
                return found == original->resources.end() ? nullptr : &*found;
            };
            const auto participant = [&](uint64_t source_id) -> const ControlCleanupResource* {
                if (claimant == sessions.end()) return nullptr;
                const auto id = ControlCleanupAdjudicationClaim::participant_resource_id(root, source_id, 15);
                const auto found = std::find_if(claimant->resources.begin(), claimant->resources.end(),
                    [&](const auto& resource) { return resource.id == id; });
                return found == claimant->resources.end() ? nullptr : &*found;
            };
            const auto persisted_veto = [&](uint64_t id) {
                const auto* resource = source_resource(id);
                return resource && resource->disposition == ControlCleanupDisposition::Retiring &&
                    !resource->effect_pending && resource->effect_not_submitted && resource->effect_sequence == 1 &&
                    resource->effect_result == Bytes({'C','I','V','1'}) && !resource->effect_intent.empty();
            };
            const auto certified = [&](uint64_t id) {
                const auto* resource = participant(id);
                return resource && resource->prepared.size() >= 4 && std::equal(resource->prepared.begin(), resource->prepared.begin() + 4, "CNP1") &&
                    resource->disposition == ControlCleanupDisposition::Verified && resource->retirement_evidence.size() == 36 &&
                    std::equal(resource->retirement_evidence.begin(), resource->retirement_evidence.begin() + 4, "CNE1");
            };
            const auto pending_receipt_resource = [&](uint64_t id) {
                return receipt != receipts.end() && std::any_of(receipt->resources.begin(), receipt->resources.end(),
                    [&](const auto& resource) { return resource.session == root && resource.id == id && resource.state == "pending"; });
            };
            const auto* lease = source_resource(206);
            const auto* power_scope = source_resource(29);
            const auto* block_scope = source_resource(18);
            const auto* wallpaper_scope = source_resource(28);
            const bool parent_scopes_pending = power_scope && block_scope && wallpaper_scope &&
                power_scope->effect_pending && block_scope->effect_pending && wallpaper_scope->effect_pending;
            check(claim && tree && sources && tree->status().complete && sources->status().complete && replayed &&
                original != sessions.end() && claimant != sessions.end() && persisted_veto(200) && persisted_veto(202) &&
                persisted_veto(204) && certified(200) && certified(202) && certified(204) &&
                !participant(206) && !participant(208) && !participant(209) && lease &&
                !lease->effect_sequence && !lease->effect_pending && parent_scopes_pending &&
                claim->current(*f.security, now, nullptr) && receipt != receipts.end() && receipt->state == "cleanup_pending" &&
                pending_receipt_resource(18) && pending_receipt_resource(28) && pending_receipt_resource(29) &&
                pending_receipt_resource(206) && std::all_of(sessions.begin(), sessions.end(), [](const auto& session) { return !session.ended; }),
                "only exact first-operation CIV1 proofs settle Power Create, BlockInput enable and wallpaper Capture; mismatched/later intents, shared lease and aggregate scopes remain pending");
        } else if (unknown_effect == 8) {
            const auto pending_source = [&](uint64_t id) {
                const auto* resource = original == sessions.end() ? nullptr : [&]() -> const ControlCleanupResource* {
                    const auto found = std::find_if(original->resources.begin(), original->resources.end(),
                        [&](const auto& item) { return item.id == id; });
                    return found == original->resources.end() ? nullptr : &*found;
                }();
                return resource && resource->disposition == ControlCleanupDisposition::Retiring &&
                    resource->effect_not_submitted && resource->effect_sequence == 1 &&
                    resource->effect_result == Bytes({'C','I','V','1'});
            };
            const auto no_participant = [&](uint64_t source_id) {
                return claimant != sessions.end() && std::none_of(claimant->resources.begin(), claimant->resources.end(),
                    [&](const auto& resource) {
                        return resource.id == ControlCleanupAdjudicationClaim::participant_resource_id(root, source_id, 15);
                    });
            };
            const bool scopes_absent = original != sessions.end() &&
                std::none_of(original->resources.begin(), original->resources.end(), [](const auto& resource) {
                    return resource.id == 18 || resource.id == 28 || resource.id == 29;
                });
            check(claim && tree && sources && tree->status().complete && sources->status().complete && replayed &&
                original != sessions.end() && claimant != sessions.end() && scopes_absent &&
                pending_source(200) && pending_source(202) && pending_source(204) &&
                no_participant(200) && no_participant(202) && no_participant(204) &&
                claim->current(*f.security, now, nullptr) && receipt != receipts.end() && receipt->state == "cleanup_pending" &&
                std::all_of(sessions.begin(), sessions.end(), [](const auto& session) { return !session.ended; }),
                "a persisted first-operation CIV1 proof without an exact same-session scope parent cannot create exit participants or finalize");
        } else if (unknown_effect == 9 || unknown_effect == 10) {
            const auto source_resource = [&](uint64_t id) -> const ControlCleanupResource* {
                if (original == sessions.end()) return nullptr;
                const auto found = std::find_if(original->resources.begin(), original->resources.end(),
                    [&](const auto& resource) { return resource.id == id; });
                return found == original->resources.end() ? nullptr : &*found;
            };
            const auto participant = [&](uint64_t id, uint8_t role) -> const ControlCleanupResource* {
                if (claimant == sessions.end()) return nullptr;
                const auto id_value = ControlCleanupAdjudicationClaim::participant_resource_id(root, id, role);
                const auto found = std::find_if(claimant->resources.begin(), claimant->resources.end(),
                    [&](const auto& resource) { return resource.id == id_value; });
                return found == claimant->resources.end() ? nullptr : &*found;
            };
            const auto* wallpaper_capture = source_resource(204);
            const auto* wallpaper_lease = source_resource(206);
            const auto* wallpaper_scope = source_resource(28);
            const auto* lease_participant = participant(206, 15);
            const auto* lease_certificate = participant(206, 13);
            const auto scope_proven = [&](uint64_t id) {
                const auto* scope_participant = participant(id, 16);
                const auto* scope_certificate = participant(id, 13);
                return scope_participant && scope_participant->prepared.size() >= 4 &&
                    std::equal(scope_participant->prepared.begin(), scope_participant->prepared.begin() + 4, "CSP2") &&
                    scope_participant->disposition == ControlCleanupDisposition::Verified &&
                    scope_participant->retirement_evidence.size() == 36 &&
                    std::equal(scope_participant->retirement_evidence.begin(), scope_participant->retirement_evidence.begin() + 4, "CSE2") &&
                    scope_certificate && scope_certificate->disposition == ControlCleanupDisposition::Verified &&
                    scope_certificate->prepared == scope_certificate->retirement_evidence;
            };
            const bool lease_certified = lease_participant && lease_participant->disposition == ControlCleanupDisposition::Verified &&
                lease_participant->retirement_evidence.size() == 36 &&
                std::equal(lease_participant->retirement_evidence.begin(), lease_participant->retirement_evidence.begin() + 4, "CNE1") &&
                lease_certificate && lease_certificate->disposition == ControlCleanupDisposition::Verified &&
                lease_certificate->prepared == lease_certificate->retirement_evidence;
            const bool lease_proof_exact = wallpaper_lease && wallpaper_lease->prepared.size() >= 4 &&
                std::equal(wallpaper_lease->prepared.begin(), wallpaper_lease->prepared.begin() + 4, "CWS1") &&
                wallpaper_lease->disposition == ControlCleanupDisposition::Retiring && !wallpaper_lease->effect_pending &&
                (unknown_effect == 9 ? (!wallpaper_lease->effect_sequence && !wallpaper_lease->effect_not_submitted &&
                    wallpaper_lease->effect_intent.empty() && wallpaper_lease->effect_result.empty()) :
                    (wallpaper_lease->effect_sequence == 1 && wallpaper_lease->effect_not_submitted &&
                    wallpaper_lease->effect_result == Bytes({'C','I','V','1'}) && !wallpaper_lease->effect_intent.empty()));
            check(claim && tree && sources && tree->status().complete && sources->status().complete && replayed &&
                original != sessions.end() && claimant != sessions.end() && wallpaper_capture &&
                wallpaper_capture->effect_not_submitted && wallpaper_capture->effect_sequence == 1 &&
                wallpaper_capture->effect_result == Bytes({'C','I','V','1'}) && lease_proof_exact && lease_certified &&
                scope_proven(18) && scope_proven(28) && !scope_proven(29) &&
                wallpaper_scope && wallpaper_scope->effect_pending && wallpaper_scope->effect_intent == Bytes({'C','S','I','1',12}) &&
                claim->current(*f.security, now, nullptr) && receipt != receipts.end() && receipt->state == "cleanup_pending" &&
                std::any_of(receipt->resources.begin(), receipt->resources.end(), [](const auto& resource) {
                    return resource.session == std::string(32, '2') && resource.id == 28 && resource.state == "pending";
                }) && std::all_of(sessions.begin(), sessions.end(), [](const auto& session) { return !session.ended; }),
                unknown_effect == 9 ? "resolved BlockInput and Wallpaper children certify their scopes; the unresolved Power child blocks its scope" :
                    "NotSubmitted Wallpaper acquisition and resolved children certify BlockInput/Wallpaper scopes while unresolved Power remains pending");
        } else if (unknown_effect == 16) {
            const auto participant = [&](uint64_t source_id, uint8_t role) -> const ControlCleanupResource* {
                if (claimant == sessions.end()) return nullptr;
                const auto id = ControlCleanupAdjudicationClaim::participant_resource_id(root, source_id, role);
                const auto found = std::find_if(claimant->resources.begin(), claimant->resources.end(),
                    [&](const auto& resource) { return resource.id == id; });
                return found == claimant->resources.end() ? nullptr : &*found;
            };
            const auto external = std::find_if(sessions.begin(), sessions.end(), [](const auto& session) {
                return session.context.session_id == std::string(32, '3');
            });
            const auto shared_lease_owner = std::find_if(sessions.begin(), sessions.end(), [](const auto& session) {
                return session.context.session_id == std::string(32, '4');
            });
            const auto external_baseline = external == sessions.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
                std::find_if(external->resources.begin(), external->resources.end(), [](const auto& resource) {
                    return resource.id == 204;
                });
            const auto shared_lease = shared_lease_owner == sessions.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
                std::find_if(shared_lease_owner->resources.begin(), shared_lease_owner->resources.end(), [](const auto& resource) {
                    return resource.id == 207;
                });
            const auto* lease = original == sessions.end() ? nullptr : [&]() -> const ControlCleanupResource* {
                const auto found = std::find_if(original->resources.begin(), original->resources.end(), [](const auto& resource) {
                    return resource.id == 206;
                });
                return found == original->resources.end() ? nullptr : &*found;
            }();
            const auto* wallpaper_scope = original == sessions.end() ? nullptr : [&]() -> const ControlCleanupResource* {
                const auto found = std::find_if(original->resources.begin(), original->resources.end(), [](const auto& resource) {
                    return resource.id == 28;
                });
                return found == original->resources.end() ? nullptr : &*found;
            }();
            const auto in_lineage = [&](const std::string& id) {
                return claim && std::any_of(claim->lineage().sessions().begin(), claim->lineage().sessions().end(),
                    [&](const auto* session) { return session->context.session_id == id; });
            };
            const auto records_sealed = [&](const std::string& id) {
                if (!claim) return false;
                const auto& records = claim->lineage().source()->records();
                for (const auto index : claim->lineage().source_records())
                    if (index < records.size() && records[index].session == id) return true;
                return false;
            };
            const bool dependencies_fenced = claim && external != sessions.end() && shared_lease_owner != sessions.end() &&
                in_lineage(std::string(32, '3')) && in_lineage(std::string(32, '4')) &&
                records_sealed(std::string(32, '3')) && records_sealed(std::string(32, '4')) &&
                external->adjudication_session == claim->owner().session_id &&
                shared_lease_owner->adjudication_session == claim->owner().session_id &&
                external->recovery_root.empty() && shared_lease_owner->recovery_root.empty();
            const bool external_baseline_pending = external != sessions.end() && !external->ended &&
                external_baseline != external->resources.end() &&
                external_baseline->disposition == ControlCleanupDisposition::Open &&
                !external_baseline->effect_pending && !external_baseline->effect_sequence &&
                external_baseline->effect_intent.empty() && external_baseline->effect_result.empty() &&
                external_baseline->retirement_evidence.empty();
            const auto* lease_exit = participant(206, 15);
            const auto* lease_certificate = participant(206, 13);
            const bool lease_terminal_certified = lease_exit && lease_exit->prepared.size() >= 4 &&
                std::equal(lease_exit->prepared.begin(), lease_exit->prepared.begin() + 4, "CNP1") &&
                lease_exit->disposition == ControlCleanupDisposition::Verified &&
                lease_exit->retirement_evidence.size() == 36 &&
                std::equal(lease_exit->retirement_evidence.begin(), lease_exit->retirement_evidence.begin() + 4, "CNE1") &&
                lease_certificate && lease_certificate->disposition == ControlCleanupDisposition::Verified &&
                lease_certificate->prepared == lease_certificate->retirement_evidence;
            const bool receipt_pending = receipt != receipts.end() && receipt->state == "cleanup_pending" &&
                std::any_of(receipt->resources.begin(), receipt->resources.end(), [&](const auto& resource) {
                    return resource.session == root && resource.id == 206 && resource.state == "pending";
                }) && std::any_of(receipt->resources.begin(), receipt->resources.end(), [&](const auto& resource) {
                    return resource.session == root && resource.id == 28 && resource.state == "pending";
                });
            const auto sequence_before_finalize = f.request.journal->sequence();
            std::string finalization_error;
            const bool finalized = claim && claim->finalize(*f.security, now, &finalization_error);
            const bool finalization_blocked = !finalized && claim && claim->current(*f.security, now, nullptr) &&
                f.request.journal->sequence() == sequence_before_finalize;
            check(claim && tree && sources && tree->status().complete && sources->status().complete && replayed &&
                original != sessions.end() && claimant != sessions.end() && lease &&
                lease->prepared.size() >= 4 && std::equal(lease->prepared.begin(), lease->prepared.begin() + 4, "CWS1") &&
                lease->disposition == ControlCleanupDisposition::Retiring && !lease->effect_sequence &&
                lease_terminal_certified && !participant(206, 17) &&
                wallpaper_scope && wallpaper_scope->effect_pending && dependencies_fenced &&
                shared_lease != (shared_lease_owner == sessions.end() ? std::vector<ControlCleanupResource>::const_iterator{} : shared_lease_owner->resources.end()) &&
                shared_lease->prepared.size() >= 4 && std::equal(shared_lease->prepared.begin(), shared_lease->prepared.begin() + 4, "CWS1") &&
                external_baseline_pending && receipt_pending && finalization_blocked,
                "a cross-session CWL1 and every lease sharing it enter the claim fence; the lease terminal is certified while the unresolved baseline keeps finalization pending");
            if (!(dependencies_fenced && external_baseline_pending && lease_terminal_certified && finalization_blocked))
                std::printf("cross-session wallpaper diagnostics: dependencies_fenced=%d baseline_pending=%d lease_certified=%d finalized=%d current=%d sequence_before=%llu sequence_after=%llu finalization_error=%s recovery_error=%s\n",
                    dependencies_fenced, external_baseline_pending, lease_terminal_certified, finalized,
                    claim && claim->current(*f.security, now, nullptr),
                    static_cast<unsigned long long>(sequence_before_finalize),
                    static_cast<unsigned long long>(f.request.journal->sequence()), finalization_error.c_str(), recovery_error.c_str());
        } else if (unknown_effect == 12 || unknown_effect == 13 || unknown_effect == 14 || unknown_effect == 15 ||
            unknown_effect == 17 || unknown_effect == 18 || unknown_effect == 19 ||
            unknown_effect == 20 || unknown_effect == 21) {
            const auto source_resource = [&](uint64_t id) -> const ControlCleanupResource* {
                if (original == sessions.end()) return nullptr;
                const auto found = std::find_if(original->resources.begin(), original->resources.end(),
                    [&](const auto& resource) { return resource.id == id; });
                return found == original->resources.end() ? nullptr : &*found;
            };
            const auto participant = [&](uint64_t source_id, uint8_t role) -> const ControlCleanupResource* {
                if (claimant == sessions.end()) return nullptr;
                const auto id = ControlCleanupAdjudicationClaim::participant_resource_id(root, source_id, role);
                const auto found = std::find_if(claimant->resources.begin(), claimant->resources.end(),
                    [&](const auto& resource) { return resource.id == id; });
                return found == claimant->resources.end() ? nullptr : &*found;
            };
            const auto* lease = source_resource(206);
            const auto* baseline = source_resource(204);
            const auto* wallpaper_scope = source_resource(28);
            const auto* lease_exit = participant(206, 17);
            const auto* unknown_release_participant = participant(206, 19);
            const auto* lease_certificate = participant(206, 13);
            const bool release = unknown_effect == 14;
            const auto resolved = lease_exit && lease_exit->prepared.size() >= 4 &&
                std::equal(lease_exit->prepared.begin(), lease_exit->prepared.begin() + 4, release ? "CWP2" : "CWP1") &&
                lease_exit->disposition == ControlCleanupDisposition::Verified &&
                lease_exit->retirement_evidence.size() == 36 &&
                std::equal(lease_exit->retirement_evidence.begin(), lease_exit->retirement_evidence.begin() + 4, release ? "CWE2" : "CWE1") &&
                lease_certificate && lease_certificate->prepared.size() >= 4 &&
                std::equal(lease_certificate->prepared.begin(), lease_certificate->prepared.begin() + 4, "CJR1") &&
                lease_certificate->disposition == ControlCleanupDisposition::Verified &&
                lease_certificate->prepared == lease_certificate->retirement_evidence;
            const bool released_sequence_two = (unknown_effect == 14 || unknown_effect == 15) && lease && lease->effect_sequence == 2 &&
                !lease->effect_pending && !lease->effect_not_submitted && lease->effect_intent.size() == 89 &&
                std::equal(lease->effect_intent.begin(), lease->effect_intent.begin() + 4, "CWA1") &&
                lease->effect_result.size() == 29 && std::equal(lease->effect_result.begin(), lease->effect_result.begin() + 4, "CWB1") &&
                lease->effect_intent[72] == 0 && lease->effect_intent[73] == 1 && lease->effect_intent[81] == 2 &&
                lease->effect_result[4] == 0 && lease->effect_result[5] == 1 && lease->effect_result[21] == 2;
            const bool sequence_three_present = unknown_effect == 17 && lease && lease->effect_sequence == 3 &&
                !lease->effect_pending && !lease->effect_not_submitted && lease->effect_intent.size() == 89 &&
                std::equal(lease->effect_intent.begin(), lease->effect_intent.begin() + 4, "CWA1") &&
                lease->effect_result.size() == 29 && std::equal(lease->effect_result.begin(), lease->effect_result.begin() + 4, "CWB1") &&
                lease->effect_intent[72] == 1 && lease->effect_intent[73] == 0 && lease->effect_intent[81] == 3 &&
                lease->effect_result[4] == 1 && lease->effect_result[5] == 0 && lease->effect_result[13] == 1 &&
                lease->effect_result[21] == 3;
            const bool sequence_three_unknown = unknown_effect == 20 && lease && lease->effect_sequence == 3 &&
                lease->effect_pending && !lease->effect_not_submitted && lease->effect_intent.size() == 89 &&
                std::equal(lease->effect_intent.begin(), lease->effect_intent.begin() + 4, "CWA1") &&
                lease->effect_intent[72] == 1 && lease->effect_intent[73] == 0 && lease->effect_intent[81] == 3 &&
                lease->effect_result.empty();
            const bool sequence_four_present = unknown_effect == 21 && lease && lease->effect_sequence == 4 &&
                !lease->effect_pending && !lease->effect_not_submitted && lease->effect_intent.size() == 89 &&
                std::equal(lease->effect_intent.begin(), lease->effect_intent.begin() + 4, "CWA1") &&
                lease->effect_result.size() == 29 && std::equal(lease->effect_result.begin(), lease->effect_result.begin() + 4, "CWB1") &&
                lease->effect_intent[72] == 0 && lease->effect_intent[73] == 1 && lease->effect_intent[81] == 4 &&
                lease->effect_result[4] == 0 && lease->effect_result[5] == 1 && lease->effect_result[13] == 0 &&
                lease->effect_result[21] == 4;
            const bool unknown_release_pending = (unknown_effect == 18 || unknown_effect == 19) && lease && lease->effect_sequence == 2 &&
                lease->effect_pending && !lease->effect_not_submitted && lease->effect_intent.size() == 89 &&
                std::equal(lease->effect_intent.begin(), lease->effect_intent.begin() + 4, "CWA1") &&
                lease->effect_intent[72] == 0 && lease->effect_result.empty();
            const bool source_exact = unknown_effect == 14 || unknown_effect == 15 ? released_sequence_two :
                unknown_effect == 17 ? sequence_three_present : unknown_effect == 20 ? sequence_three_unknown :
                unknown_effect == 21 ? sequence_four_present : (unknown_effect == 18 || unknown_effect == 19) ? unknown_release_pending :
                lease && lease->effect_sequence == 1 && !lease->effect_pending &&
                !lease->effect_not_submitted && lease->effect_intent.size() >= 4 &&
                std::equal(lease->effect_intent.begin(), lease->effect_intent.begin() + 4, "CWA1") &&
                lease->effect_result.size() == 29 &&
                std::equal(lease->effect_result.begin(), lease->effect_result.begin() + 4, "CWB1");
            const auto* baseline_successor = participant(204, 18);
            const auto* baseline_certificate = participant(204, 13);
            const auto* wallpaper_scope_participant = participant(28, 16);
            const auto* wallpaper_scope_certificate = participant(28, 13);
            const auto* power_scope = source_resource(29);
            const bool baseline_recovered = baseline && baseline->effect_sequence == 1 && !baseline->effect_pending &&
                baseline->effect_result.size() >= 4 && std::equal(baseline->effect_result.begin(), baseline->effect_result.begin() + 4, "CWR1") &&
                baseline_successor && baseline_successor->prepared.size() >= 4 &&
                std::equal(baseline_successor->prepared.begin(), baseline_successor->prepared.begin() + 4, "CWP3") &&
                baseline_successor->disposition == ControlCleanupDisposition::Verified &&
                baseline_certificate && baseline_certificate->disposition == ControlCleanupDisposition::Verified &&
                baseline_certificate->prepared == baseline_certificate->retirement_evidence;
            const bool baseline_history_unknown = unknown_effect == 19 && baseline && baseline->effect_sequence == 2 &&
                baseline->effect_pending && !baseline->effect_not_submitted && baseline->effect_result.empty() &&
                baseline_successor == nullptr && baseline_certificate == nullptr;
            const bool unknown_release_owner_settled = unknown_effect == 18 && unknown_release_participant &&
                unknown_release_participant->prepared.size() >= 4 &&
                std::equal(unknown_release_participant->prepared.begin(), unknown_release_participant->prepared.begin() + 4, "CWP4") &&
                unknown_release_participant->disposition == ControlCleanupDisposition::Verified &&
                unknown_release_participant->retirement_evidence.size() == 36 &&
                std::equal(unknown_release_participant->retirement_evidence.begin(),
                    unknown_release_participant->retirement_evidence.begin() + 4, "CWE4") &&
                lease_certificate && lease_certificate->prepared.size() >= 4 &&
                std::equal(lease_certificate->prepared.begin(), lease_certificate->prepared.begin() + 4, "CJR1") &&
                lease_certificate->disposition == ControlCleanupDisposition::Verified &&
                lease_certificate->prepared == lease_certificate->retirement_evidence;
            const bool wallpaper_scope_recovered = wallpaper_scope_participant &&
                wallpaper_scope_participant->prepared.size() >= 4 &&
                std::equal(wallpaper_scope_participant->prepared.begin(), wallpaper_scope_participant->prepared.begin() + 4, "CSP2") &&
                wallpaper_scope_participant->disposition == ControlCleanupDisposition::Verified &&
                wallpaper_scope_certificate && wallpaper_scope_certificate->disposition == ControlCleanupDisposition::Verified &&
                wallpaper_scope_certificate->prepared == wallpaper_scope_certificate->retirement_evidence;
            const bool power_scope_pending = power_scope && power_scope->effect_pending && power_scope->effect_intent == Bytes({'C','S','I','1',13}) &&
                participant(29, 16) == nullptr;
            const bool success = unknown_effect == 12 || unknown_effect == 14;
            const auto receipt_state_for = [&](uint64_t id, const std::string& state) {
                return receipt != receipts.end() && std::any_of(receipt->resources.begin(), receipt->resources.end(),
                    [&](const auto& item) { return item.session == root && item.id == id && item.state == state; });
            };
            const bool receipt_states = receipt != receipts.end() && receipt->state == "cleanup_pending" &&
                receipt_state_for(204, "pending") &&
                receipt_state_for(28, "pending") && receipt_state_for(29, "pending");
            const bool lease_receipt_pending = receipt_state_for(206, "pending");
            bool release_finalization_blocked_by_scope = unknown_effect != 14;
            bool source_unchanged_after_finalize = true;
            if (unknown_effect == 14 && claim) {
                const auto before = f.request.journal->sequence();
                std::string finalization_error;
                const bool finalized = claim->finalize(*f.security, now, &finalization_error);
                release_finalization_blocked_by_scope = !finalized && claim->current(*f.security, now, nullptr) &&
                    f.request.journal->sequence() == before && finalization_error.find(":29 tag=CSP1") != std::string::npos;
                if (!release_finalization_blocked_by_scope)
                    std::printf("wallpaper sequence 2 diagnostics: resolved=%d cert=%d source_exact=%d baseline=%d wallpaper_scope=%d power_scope=%d finalized=%d current=%d sequence_before=%llu sequence_after=%llu finalization_error=%s recovery_error=%s\n",
                        resolved, lease_certificate != nullptr, source_exact, baseline_recovered, wallpaper_scope_recovered,
                        power_scope_pending, finalized,
                        claim->current(*f.security, now, nullptr), static_cast<unsigned long long>(before),
                        static_cast<unsigned long long>(f.request.journal->sequence()), finalization_error.c_str(), recovery_error.c_str());
            } else if ((unknown_effect == 17 || unknown_effect == 18 || unknown_effect == 19 ||
                unknown_effect == 20 || unknown_effect == 21) && claim) {
                const auto before = f.request.journal->sequence();
                std::string finalization_error;
                const bool finalized = claim->finalize(*f.security, now, &finalization_error);
                release_finalization_blocked_by_scope = !finalized && claim->current(*f.security, now, nullptr) &&
                    f.request.journal->sequence() == before;
                const auto after_finalize_sessions = f.request.journal->sessions();
                const auto after_finalize_owner = std::find_if(after_finalize_sessions.begin(), after_finalize_sessions.end(),
                    [&](const auto& session) { return session.context.session_id == root; });
                const auto after_finalize_lease = after_finalize_owner == after_finalize_sessions.end() ?
                    std::vector<ControlCleanupResource>::const_iterator{} :
                    std::find_if(after_finalize_owner->resources.begin(), after_finalize_owner->resources.end(),
                        [](const auto& resource) { return resource.id == 206; });
                source_unchanged_after_finalize = lease && after_finalize_owner != after_finalize_sessions.end() &&
                    after_finalize_lease != after_finalize_owner->resources.end() && *after_finalize_lease == *lease;
            }
            check(claim && tree && sources && tree->status().complete && sources->status().complete && replayed &&
                original != sessions.end() && claimant != sessions.end() && source_exact &&
                (unknown_effect == 19 ? baseline_history_unknown : baseline_recovered) && power_scope_pending &&
                receipt_states && lease_receipt_pending &&
                source_unchanged_after_finalize &&
                (success ? resolved && wallpaper_scope_recovered :
                    unknown_effect == 18 ? unknown_release_baseline_recovery && unknown_release_owner_settled &&
                        wallpaper_scope_recovered && !lease_exit && !resolved :
                    unknown_effect == 19 ? baseline_history_unknown &&
                        !unknown_release_participant && !lease_certificate && !wallpaper_scope_recovered && !lease_exit && !resolved :
                    !lease_exit && !lease_certificate && !resolved && !wallpaper_scope_recovered) &&
                release_finalization_blocked_by_scope &&
                wallpaper_scope && wallpaper_scope->effect_pending &&
                ((unknown_effect != 18 && unknown_effect != 19) || wallpaper_api_calls == 0) &&
                claim->current(*f.security, now, nullptr) &&
                std::all_of(sessions.begin(), sessions.end(), [](const auto& session) { return !session.ended; }),
                success ? (release ? "sequence 2 lease and Capture-only baseline settle with replayable proof; unresolved Power scope keeps finalization pending" :
                    "successful acquisition and Capture-only baseline settle with replayable proof; unresolved Power scope keeps finalization pending") :
                    unknown_effect == 15 ? "a mismatched sequence 2 release remains pending while its no-Remove baseline settles" :
                    unknown_effect == 17 ? "a known but unsupported sequence 3 lease operation remains pending and blocks finalization" :
                    unknown_effect == 18 ? "role 19 settles only the dead lease owner after its same-claim role 18 baseline proof; source release remains unknown" :
                    unknown_effect == 19 ? "an unknown baseline setter prevents role 18 and role 19 settlement without invoking Wallpaper APIs" :
                    unknown_effect == 20 ? "an unknown sequence 3 lease result remains byte-for-byte pending and blocks finalization" :
                    unknown_effect == 21 ? "a known sequence 4 lease history remains unsupported and byte-for-byte pending" :
                    "a mismatched acquisition count remains pending while its no-Remove baseline settles");
        } else if (unknown_effect == 11) {
            const auto participant = [&](uint64_t id, uint8_t role) -> const ControlCleanupResource* {
                if (claimant == sessions.end()) return nullptr;
                const auto participant_id = ControlCleanupAdjudicationClaim::participant_resource_id(root, id, role);
                const auto found = std::find_if(claimant->resources.begin(), claimant->resources.end(),
                    [&](const auto& resource) { return resource.id == participant_id; });
                return found == claimant->resources.end() ? nullptr : &*found;
            };
            size_t scope_participants = 0, scope_certificates = 0;
            bool exact_scope_lineage = true;
            const auto scope_contains_child = [](const ControlCleanupResource* scope, uint64_t wanted_id, uint8_t wanted_kind) {
                if (!scope || scope->prepared.size() < 4 ||
                    !std::equal(scope->prepared.begin(), scope->prepared.begin() + 4, "CSP2")) return false;
                const auto& bytes = scope->prepared;
                size_t at = 4;
                const auto number = [&](unsigned width, uint64_t& value) {
                    if (width > 8 || at > bytes.size() || bytes.size() - at < width) return false;
                    value = 0;
                    for (unsigned n = 0; n < width; ++n) value |= uint64_t(bytes[at++]) << (8 * n);
                    return true;
                };
                const auto skip = [&](uint64_t length) {
                    if (at > bytes.size() || length > bytes.size() - at) return false;
                    at += static_cast<size_t>(length); return true;
                };
                const auto text = [&]() {
                    uint64_t length = 0;
                    return number(4, length) && skip(length);
                };
                uint64_t source_length = 0, parent_id = 0, count = 0;
                if (!number(4, source_length) || source_length != 32 || !skip(source_length) ||
                    !number(8, parent_id) || !skip(32) || !number(4, count) || count > 1024) return false;
                bool found = false;
                for (uint64_t n = 0; n < count; ++n) {
                    uint64_t child_id = 0, kind = 0, role = 0;
                    if (!number(8, child_id) || !number(1, kind) || !skip(32) || !number(1, role)) return false;
                    if (role && (!text() || !skip(8) || !text() || !skip(8))) return false;
                    if (!skip(32)) return false;
                    found |= child_id == wanted_id && kind == wanted_kind;
                }
                uint64_t exit_length = 0;
                return number(4, exit_length) && exit_length == 45 && skip(exit_length) && at == bytes.size() &&
                    parent_id != wanted_id && found;
            };
            for (uint8_t raw = static_cast<uint8_t>(ControlCleanupResourceKind::BlockInput);
                 raw <= static_cast<uint8_t>(ControlCleanupResourceKind::Power); ++raw) {
                if (raw == static_cast<uint8_t>(ControlCleanupResourceKind::Transport)) continue;
                const uint64_t parent_id = 16 + raw;
                const auto* scope = participant(parent_id, 16);
                const auto* certificate = participant(parent_id, 13);
                const bool scope_valid = scope && scope->kind == static_cast<ControlCleanupResourceKind>(raw) &&
                    scope->prepared.size() >= 4 && std::equal(scope->prepared.begin(), scope->prepared.begin() + 4, "CSP2") &&
                    scope->disposition == ControlCleanupDisposition::Verified && !scope->effect_pending &&
                    scope->retirement_evidence.size() == 36 &&
                    std::equal(scope->retirement_evidence.begin(), scope->retirement_evidence.begin() + 4, "CSE2");
                const bool certificate_valid = certificate && certificate->prepared.size() >= 4 &&
                    std::equal(certificate->prepared.begin(), certificate->prepared.begin() + 4, "CJR1") &&
                    certificate->disposition == ControlCleanupDisposition::Verified &&
                    certificate->prepared == certificate->retirement_evidence;
                if (!scope_valid || !certificate_valid)
                    std::printf("scope aggregate missing: kind=%u parent=%llu participant=%d certificate=%d\n",
                        static_cast<unsigned>(raw), static_cast<unsigned long long>(parent_id), scope_valid, certificate_valid);
                exact_scope_lineage &= scope_valid && certificate_valid;
                if (raw == static_cast<uint8_t>(ControlCleanupResourceKind::BlockInput)) {
                    const auto* low_id_participant = participant(4, 15);
                    const auto* low_id_certificate = participant(4, 13);
                    exact_scope_lineage &= scope_contains_child(scope, 4, raw) && low_id_participant &&
                        low_id_participant->disposition == ControlCleanupDisposition::Verified &&
                        low_id_participant->prepared.size() >= 4 &&
                        std::equal(low_id_participant->prepared.begin(), low_id_participant->prepared.begin() + 4, "CNP1") &&
                        low_id_certificate && low_id_certificate->disposition == ControlCleanupDisposition::Verified &&
                        low_id_certificate->prepared == low_id_certificate->retirement_evidence;
                }
                scope_participants += scope_valid;
                scope_certificates += certificate_valid;
            }
            const bool all_finalized = std::all_of(sessions.begin(), sessions.end(), [](const auto& session) {
                return session.ended && session.verified();
            });
            const bool receipt_complete = receipt != receipts.end() && receipt->state == "complete" &&
                std::all_of(receipt->resources.begin(), receipt->resources.end(), [](const auto& resource) {
                    return resource.state == "verified";
                });
            const bool claim_current = claim && claim->current(*f.security, now, nullptr);
            if (!(exact_scope_lineage && scope_participants == 11 && scope_certificates == 11 && all_finalized &&
                !claim_current && receipt_complete)) {
                std::printf("scope aggregate diagnostics: exact=%d participants=%zu certificates=%zu finalized=%d claim_current=%d receipt=%s error=%s recovery=%s\n",
                    exact_scope_lineage, scope_participants, scope_certificates, all_finalized, claim_current,
                    receipt == receipts.end() ? "missing" : receipt->state.c_str(), f.error.c_str(), recovery_error.c_str());
                if (original != sessions.end()) for (const auto& resource : original->resources)
                    if (resource.kind == ControlCleanupResourceKind::BlockInput)
                        std::printf("scope BlockInput source: id=%llu disposition=%u pending=%d sequence=%llu prepared=%.*s intent=%zu result=%zu\n",
                            static_cast<unsigned long long>(resource.id), static_cast<unsigned>(resource.disposition), resource.effect_pending,
                            static_cast<unsigned long long>(resource.effect_sequence), static_cast<int>(std::min<size_t>(4, resource.prepared.size())),
                            resource.prepared.data(), resource.effect_intent.size(), resource.effect_result.size());
                if (claimant != sessions.end()) for (const auto& resource : claimant->resources)
                    if (resource.prepared.size() >= 4 &&
                        (std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CNP1") ||
                         std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CSP2") ||
                         std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CJR1")))
                        std::printf("scope participant: id=%llu tag=%.*s disposition=%u\n",
                            static_cast<unsigned long long>(resource.id), 4, resource.prepared.data(), static_cast<unsigned>(resource.disposition));
            }
            check(claim && tree && sources && tree->status().complete && sources->status().complete && replayed &&
                exact_scope_lineage && scope_participants == 11 && scope_certificates == 11 && all_finalized &&
                !claim_current && receipt_complete,
                "all 11 application scopes replay from complete child inventories and exact terminal certificates before transaction finalization");
        } else {
            const auto source_resource = [&](uint64_t id) -> const ControlCleanupResource* {
                if (original == sessions.end()) return nullptr;
                const auto found = std::find_if(original->resources.begin(), original->resources.end(),
                    [&](const auto& resource) { return resource.id == id; });
                return found == original->resources.end() ? nullptr : &*found;
            };
            const auto has_tag = [](const ControlCleanupResource* resource, const char* tag) {
                return resource && resource->prepared.size() >= 4 &&
                    std::equal(resource->prepared.begin(), resource->prepared.begin() + 4, tag);
            };
            const auto untouched_resource = [](const ControlCleanupResource* resource) {
                return resource && !resource->effect_pending && !resource->effect_not_submitted && !resource->effect_sequence &&
                    resource->effect_intent.empty() && resource->effect_result.empty() &&
                    resource->retirement_evidence.empty() &&
                    resource->disposition == ControlCleanupDisposition::Open;
            };
            const auto* power_preparation = source_resource(200);
            const auto* block_input_preparation = source_resource(202);
            const auto* wallpaper_preparation = source_resource(204);
            const auto* wallpaper_lease_preparation = source_resource(206);
            const bool untouched = power_preparation && block_input_preparation && wallpaper_preparation && wallpaper_lease_preparation &&
                has_tag(power_preparation, "CPL1") && has_tag(block_input_preparation, "CBL1") &&
                has_tag(wallpaper_preparation, "CWL1") && has_tag(wallpaper_lease_preparation, "CWS1") &&
                untouched_resource(power_preparation) && untouched_resource(block_input_preparation) &&
                untouched_resource(wallpaper_preparation) && untouched_resource(wallpaper_lease_preparation);
            const bool no_native_certificates = claimant != sessions.end() && std::none_of(
                claimant->resources.begin(), claimant->resources.end(), [&](const auto& resource) {
                    return resource.id == ControlCleanupAdjudicationClaim::participant_resource_id(root, 200, 15) ||
                        resource.id == ControlCleanupAdjudicationClaim::participant_resource_id(root, 202, 15) ||
                        resource.id == ControlCleanupAdjudicationClaim::participant_resource_id(root, 204, 15) ||
                        resource.id == ControlCleanupAdjudicationClaim::participant_resource_id(root, 206, 15);
                });
            const auto pending_receipt_resource = [&](uint64_t id) {
                return receipt != receipts.end() && std::any_of(receipt->resources.begin(), receipt->resources.end(),
                    [&](const auto& resource) { return resource.id == id && resource.state == "pending"; });
            };
            check(claim && tree && sources && tree->status().complete && sources->status().complete && replayed &&
                claimant != sessions.end() && claim->current(*f.security, now, nullptr) && untouched && no_native_certificates &&
                receipt != receipts.end() && receipt->state == "cleanup_pending" && pending_receipt_resource(200) &&
                pending_receipt_resource(202) && pending_receipt_resource(204) && pending_receipt_resource(206) &&
                std::all_of(sessions.begin(), sessions.end(), [](const auto& session) { return !session.ended; }),
                "persisted CPL1/CBL1/CWL1/CWS1 preparations without durable API dispatch evidence remain pending and block finalization");
        }
        if (!claim || !tree || !sources) std::printf("never-submitted recovery: %s %s\n", f.error.c_str(), recovery_error.c_str());
    }
}
void adjudication_worker_coordinator_refusals() {
    AdjudicationFixture f; if (!f.ready()) { check(false, "worker coordinator refusal source opens"); return; }
    ControlCleanupCoordinator coordinator(f.request.journal);
    auto h = f.ticket(f.request, "worker-coordinator-no-ticket-proof");
    h.ticket.proof[0] ^= 1;
    const auto before = f.request.journal->head();
    check(!coordinator.adjudicate(f.request.producers->lineage()->original().context.session_id,
        h.value, "127.0.0.1:49322", h.ticket, *f.security, now, &f.error) &&
        !f.error.empty() && f.request.journal->head() == before &&
        f.request.journal->sessions().size() == 1,
        "invalid client possession proof is refused before any whole-source fence or partial claim is written");
}
void adjudication_claims() {
    AdjudicationFixture f; if (!f.ready(2)) { check(false, "adjudication lost receive claim source opens"); return; }
    auto second = f.request; second.owner.session_id = generate_control_cleanup_id(); second.owner.runtime_id = generate_control_cleanup_id();
    auto ga = f.grant("adjudication-a"), gb = f.grant("adjudication-b", &second);
    if (!ga || !gb) { check(false, "two current adjudication grants mint"); return; }
    auto wrong_subject = f.request;
    wrong_subject.owner.session_id = generate_control_cleanup_id(); wrong_subject.owner.runtime_id = generate_control_cleanup_id();
    wrong_subject.owner.subject = "bob";
    const auto before_wrong_subject = f.request.journal->sequence();
    const auto head_before_wrong_subject = f.request.journal->head();
    check(!f.grant("adjudication-wrong-subject", &wrong_subject) &&
        f.request.journal->sequence() == before_wrong_subject && f.request.journal->head() == head_before_wrong_subject,
        "a different subject cannot obtain a source-bound grant or write any claim history");
    const auto before = f.request.journal->sequence();
    std::shared_ptr<ControlCleanupAdjudicationClaim> a, b; std::string ea, eb;
    std::thread ta([&] { a = f.request.journal->claim_adjudication(*f.security, ga, now, &ea); });
    std::thread tb([&] { b = f.request.journal->claim_adjudication(*f.security, gb, now, &eb); }); ta.join(); tb.join();
    const auto winner = a ? a : b;
    check(bool(a) != bool(b) && f.request.journal->sequence() == before + 1, "concurrent complete-source claims publish exactly one atomic transaction fence");
    if (!winner) return;
    const auto loser_grant = a ? gb : ga;
    const auto after_winner_claim = f.request.journal->sequence();
    const auto loser_head = f.request.journal->head();
    std::string loser_error;
    const auto overlapping = f.request.journal->claim_adjudication(*f.security, loser_grant, now, &loser_error);
    check(!overlapping && !loser_error.empty() && f.request.journal->sequence() == after_winner_claim &&
        f.request.journal->head() == loser_head && winner->current(*f.security, now, &f.error),
        "a second authorized grant cannot overlap the winning fence or change its journal head");
    const auto snapshot = f.request.journal->store_history(&f.error);
    if (!snapshot) { check(false, "acknowledged adjudication frame fully replays"); return; }
    bool intact = snapshot && winner->current(*f.security, now, &f.error);
    for (const auto* old : winner->lineage().sessions()) {
        const auto s = std::find_if(snapshot->sessions().begin(), snapshot->sessions().end(), [&](const auto& value) { return value.context.session_id == old->context.session_id; });
        intact &= s != snapshot->sessions().end() && s->context == old->context && s->resources == old->resources && s->ended == old->ended &&
            s->adjudication_session == winner->owner().session_id && s->outstanding();
        check(!f.request.journal->end(old->context.session_id, &f.error) &&
            !f.request.journal->prepare(old->context.session_id, 3000, ControlCleanupResourceKind::Media, {1}, &f.error) &&
            !f.request.journal->retire(old->context.session_id, old->resources.front().id, &f.error) &&
            !f.request.journal->effect_result(old->context.session_id, old->resources.front().id, 1, {1}, &f.error) &&
            !f.request.journal->abandon(old->context.session_id, old->resources.front().id, {1}, &f.error),
            "whole-source fence denies old End, Prepare, retirement, fabricated Result and abandonment");
    }
    check(intact && winner->lineage().sessions().size() == 2, "original unknown effects and lost-ACK participant remain byte-for-byte intact behind the adjudicator");
    const auto later = snapshot ? ControlCleanupRecoveryLineage::read(snapshot, winner->lineage().original().context.session_id, &f.error) : nullptr;
    check(later && later->sessions().size() == 3 && !ControlCleanupRecoveryProducerSet::observe(later, &f.error),
        "complete replay includes the adjudicator and cannot replace its live process with another claimed exit");
    auto unrelated = f.request.owner; unrelated.session_id = generate_control_cleanup_id(); unrelated.runtime_id = generate_control_cleanup_id();
    check(f.request.journal->begin(unrelated, &f.error) && winner->current(*f.security, now, &f.error),
        "unrelated transactions do not invalidate the acknowledged protected source of the winning claim");
    const auto before_finalize = f.request.journal->sequence();
    check(!winner->finalize(*f.security, now, &f.error) && !f.error.empty() &&
        f.request.journal->sequence() == before_finalize && winner->current(*f.security, now, &f.error),
        "whole-transaction finalization refuses unresolved source effects and preserves the complete live fence");
    f.security->set_config(f.security->config());
    check(!winner->current(*f.security, now, &f.error), "actual security configuration replacement invalidates acknowledged adjudication authority");
}
void adjudication_finalization() {
    AdjudicationFixture f;
    if (!f.ready_clean_lineage()) { check(false, "clean original transaction and producer exit reconstruct"); return; }
    auto grant = f.grant("adjudication-finalization");
    auto claim = grant ? f.request.journal->claim_adjudication(*f.security, grant, now, &f.error) : nullptr;
    const auto before = f.request.journal->sequence();
    const bool finalized = claim && claim->finalize(*f.security, now, &f.error);
    auto sessions = f.request.journal->sessions();
    const auto claimant = claim ? std::find_if(sessions.begin(), sessions.end(), [&](const auto& session) {
        return session.context == claim->owner();
    }) : sessions.end();
    check(finalized && f.request.journal->sequence() == before + 1 && sessions.size() == 2 &&
        std::all_of(sessions.begin(), sessions.end(), [](const auto& session) { return session.ended && session.verified(); }) &&
        claimant != sessions.end() && !claim->current(*f.security, now, nullptr),
        "a fully verified lineage finalizes atomically and retires its adjudication claim");
    if (!finalized || claimant == sessions.end()) { std::printf("adjudication finalization: %s\n", f.error.c_str()); return; }
    const auto proof_resource = std::find_if(claimant->resources.begin(), claimant->resources.end(), [](const auto& resource) {
        return resource.id == ControlCleanupAdjudicationClaim::resource_id;
    });
    check(proof_resource != claimant->resources.end() && proof_resource->retirement_evidence.size() == 36 &&
        std::equal(proof_resource->retirement_evidence.begin(), proof_resource->retirement_evidence.begin() + 4, "CJF1"),
        "finalization persists the canonical lineage digest as the claim terminal proof");
    const auto store = f.request.owner.store; const auto root = f.scratch.base / "producer" / "journal";
    claim.reset(); grant.reset(); f.request.journal.reset();
    const auto reopened = ControlCleanupJournal::open(root.wstring(), store, &f.error);
    const auto replayed = reopened ? reopened->sessions() : std::vector<ControlCleanupSession>{};
    if (!reopened) std::printf("adjudication finalization replay: %s\n", f.error.c_str());
    check(reopened && replayed.size() == 2 && std::all_of(replayed.begin(), replayed.end(),
        [](const auto& session) { return session.ended && session.verified(); }),
        "finalized root and claimant remain terminal after full journal replay");
}
void adjudication_finalization_with_tree_certificates() {
    AdjudicationFixture f;
    if (!f.ready_predecessor_tree(true)) { std::printf("certified tree source: %s\n", f.error.c_str()); check(false, "complete predecessor tree and durable source certificates reconstruct with an unrelated unknown Input effect"); return; }
    auto grant = f.grant("adjudication-tree-finalization");
    auto claim = grant ? f.request.journal->claim_adjudication(*f.security, grant, now, &f.error) : nullptr;
    std::string tree_error;
    auto tree = claim ? ControlCleanupFileTreeRecovery::allocate(claim, f.security, [] { return now; }, &tree_error) : nullptr;
    const bool recovered = tree && tree->reconcile(&tree_error) && tree->status().complete;
    const auto sessions = f.request.journal->sessions();
    size_t certificates = 0;
    for (const auto& session : sessions) if (claim && session.context == claim->owner())
        certificates += std::count_if(session.resources.begin(), session.resources.end(), [](const auto& resource) {
            return resource.prepared.size() >= 4 && std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CJR1") &&
                resource.disposition == ControlCleanupDisposition::Verified;
        });
    const auto before_finalize = f.request.journal->sequence();
    const bool finalized = claim && claim->finalize(*f.security, now, &f.error);
    std::string unresolved_input;
    for (const auto& session : sessions) for (const auto& resource : session.resources) {
        if (resource.kind == ControlCleanupResourceKind::Input && resource.disposition != ControlCleanupDisposition::Verified) {
            unresolved_input = "source resource " + session.context.session_id + ":" + std::to_string(resource.id) + " tag=";
            break;
        }
    }
    if (!(recovered && certificates > 0 && !finalized && f.request.journal->sequence() == before_finalize &&
        claim->current(*f.security, now, nullptr) && !unresolved_input.empty() && f.error.find(unresolved_input) != std::string::npos))
        std::printf("tree finalization diagnostics: recovered=%d certs=%zu finalized=%d input=%s error=%s sequence_before=%llu sequence_after=%llu\n",
            recovered, certificates, finalized, unresolved_input.c_str(), f.error.c_str(),
            static_cast<unsigned long long>(before_finalize), static_cast<unsigned long long>(f.request.journal->sequence()));
    check(recovered && certificates > 0 && !finalized && f.request.journal->sequence() == before_finalize &&
        claim->current(*f.security, now, nullptr) && std::any_of(sessions.begin(), sessions.end(), [](const auto& session) {
            return std::any_of(session.resources.begin(), session.resources.end(), [](const auto& resource) {
                return resource.kind == ControlCleanupResourceKind::Input && resource.disposition != ControlCleanupDisposition::Verified;
            });
        }) && !unresolved_input.empty() && f.error.find(unresolved_input) != std::string::npos,
        "CJR1 tree certificates survive recovery, while an unrelated native Input obligation remains the exact finalization blocker");
    if (recovered && !finalized) std::printf("tree finalization correctly pending: %s\n", f.error.c_str());
}
void adjudication_faults_and_stale() {
    for (auto point : {ControlCleanupWritePoint::Staged, ControlCleanupWritePoint::Written, ControlCleanupWritePoint::Flushed, ControlCleanupWritePoint::Published}) {
        bool armed = false; ControlCleanupJournalOptions options;
        options.write_checkpoint = [&](auto at) { if (armed && at == point) { armed = false; return false; } return true; };
        AdjudicationFixture f; if (!f.ready(0, options)) { check(false, "adjudication publication fault fixture opens"); continue; }
        auto grant = f.grant("adjudication-fault"); const auto before = f.request.journal->sequence(); armed = true;
        check(!f.request.journal->claim_adjudication(*f.security, grant, now, &f.error) && f.request.journal->sequence() == before,
            "unacknowledged adjudication publication returns no process-local/native capability");
        if (point == ControlCleanupWritePoint::Published) {
            check(f.request.journal->requires_reopen() && f.request.journal->reconcile(&f.error) && f.request.journal->sequence() == before + 1 &&
                !f.request.journal->claim_adjudication(*f.security, grant, now, &f.error), "reconcile retains the lost-ACK transaction fence and cannot adopt the old grant");
        } else check(!f.request.journal->requires_reopen() && bool(f.request.journal->claim_adjudication(*f.security, grant, now, &f.error)),
            "pre-publication rejection can retry the same exact grant without leaving a pending final frame");
    }
    AdjudicationFixture f; if (!f.ready()) { check(false, "stale adjudication source opens"); return; }
    auto grant = f.grant("adjudication-stale"); auto unrelated = f.request.owner;
    unrelated.session_id = generate_control_cleanup_id(); unrelated.runtime_id = generate_control_cleanup_id();
    const auto source_count = f.request.journal->sessions().size();
    check(f.request.journal->begin(unrelated, &f.error) && !f.request.journal->claim_adjudication(*f.security, grant, now, &f.error) &&
        f.request.journal->sessions().size() == source_count + 1, "append after source verification refuses the stale claim without a partial source fence");
    ControlCleanupJournalOptions limits; limits.max_sessions = 1; AdjudicationFixture limited;
    if (!limited.ready(0, limits)) { check(false, "bounded adjudication source opens"); return; }
    const auto bounded = limited.grant("adjudication-capacity"); const auto before = limited.request.journal->head();
    check(bounded && !limited.request.journal->claim_adjudication(*limited.security, bounded, now, &limited.error) &&
        limited.request.journal->head() == before && limited.request.journal->sessions().size() == 1 &&
        limited.request.journal->sessions().front().adjudication_session.empty(), "insufficient session capacity refuses the entire claim without partial fencing");
}
void adjudication_departed_successors() {
    for (unsigned mode : {0u, 1u}) {
        AdjudicationFixture f; if (!f.ready(mode, {}, true)) { std::printf("successor: %s\n", f.error.c_str()); check(false, "actual acknowledged/lost-ACK adjudicator exits"); continue; }
        const auto& source = *f.request.producers->lineage(); const auto previous = source.original().adjudication_session;
        const auto grant = f.grant("adjudication-departed-successor");
        const auto claim = f.request.journal->claim_adjudication(*f.security, grant, now, &f.error);
        check(source.sessions().size() == 2 && !previous.empty() && claim && claim->current(*f.security, now, &f.error),
            "new independent authorization and actual all-participant exits transfer an acknowledged or lost-ACK adjudication fence");
        if (!claim) continue;
        const auto snapshot = f.request.journal->store_history(&f.error);
        const auto lineage = snapshot ? ControlCleanupRecoveryLineage::read(snapshot, source.original().context.session_id, &f.error) : nullptr;
        const auto& record = snapshot->records().back().operation;
        check(lineage && lineage->sessions().size() == 3 && record.kind == ControlCleanupRecordKind::AdjudicationClaim && record.claim &&
            record.claim->predecessor == previous && record.claim->source_sessions.size() == 2 && lineage->pending_effects() == source.pending_effects(),
            "successor source retains the exact predecessor, complete claim scope and all original pending effects");
    }
}
void adjudication_barrier_departed_producer_outcomes() {
    for (const bool pid_reused : {false, true}) for (const bool original_terminal : {false, true}) {
        AdjudicationFixture f;
        if (!f.ready_barrier_only(pid_reused, original_terminal)) { std::printf("barrier-only source: %s\n", f.error.c_str()); check(false, "barrier-only source and producer observation reconstruct"); continue; }
        const auto& observed = f.request.producers->exits().front();
        const auto expected = pid_reused ? Outcome::PidReused : Outcome::Absent;
        auto claim = f.request.journal->claim_adjudication(*f.security,
            f.grant(std::string("barrier-") + (pid_reused ? "pid-reused" : "pid-absent") + (original_terminal ? "-closed" : "-open")), now, &f.error);
        std::string tree_error;
        auto tree = claim ? ControlCleanupFileTreeRecovery::allocate(claim, f.security, [] { return now; }, &tree_error) : nullptr;
        const bool complete = tree && tree->reconcile(&tree_error);
        const auto state = tree ? tree->status() : ControlCleanupFileTreeRecoveryStatus{};
        const auto participant = claim ? ControlCleanupAdjudicationClaim::participant_resource_id(
            claim->lineage().original().context.session_id, 77, 4) : 0;
        const auto owner = claim ? f.request.journal->sessions() : std::vector<ControlCleanupSession>{};
        const auto successor = claim ? std::find_if(owner.begin(), owner.end(), [&](const auto& session) {
            return session.context.session_id == claim->owner().session_id;
        }) : owner.end();
        const auto resource = successor == owner.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
            std::find_if(successor->resources.begin(), successor->resources.end(), [participant](const auto& value) { return value.id == participant; });
        const bool terminal = successor != owner.end() && resource != successor->resources.end() &&
            resource->disposition == ControlCleanupDisposition::Verified && resource->retirement_evidence.size() > 4 &&
            std::equal(resource->retirement_evidence.begin(), resource->retirement_evidence.begin() + 4, "CTE6");
        const auto exit_observation = observed ? adjudication_exit_observation(*observed) : Bytes{};
        const bool bound = terminal && std::search(resource->retirement_evidence.begin(), resource->retirement_evidence.end(),
            exit_observation.begin(), exit_observation.end()) != resource->retirement_evidence.end();
        const Bytes expected_terminal = terminal ? resource->retirement_evidence : Bytes{};
        check(observed && observed->outcome() == expected && complete && state.complete && state.pending == 0 && bound,
            "barrier recovery uses exact absent/PID-reused exit evidence even when the original barrier terminal was never persisted");
        std::string rebuild_error;
        const auto rebuilt = claim ? ControlCleanupFileTreeRecovery::allocate(claim, f.security, [] { return now; }, &rebuild_error) : nullptr;
        const bool rebuilt_complete = rebuilt && rebuilt->reconcile(&rebuild_error);
        const auto rebuilt_sessions = f.request.journal->sessions();
        const auto rebuilt_owner = claim ? std::find_if(rebuilt_sessions.begin(), rebuilt_sessions.end(), [&](const auto& session) {
            return session.context == claim->owner();
        }) : rebuilt_sessions.end();
        const auto rebuilt_resource = rebuilt_owner == rebuilt_sessions.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
            std::find_if(rebuilt_owner->resources.begin(), rebuilt_owner->resources.end(), [participant](const auto& value) { return value.id == participant; });
        check(rebuilt_complete && rebuilt && rebuilt->status().complete && rebuilt_owner != rebuilt_sessions.end() &&
            rebuilt_resource != rebuilt_owner->resources.end() &&
            rebuilt_resource->retirement_evidence == expected_terminal,
            "same-claim barrier reconstruction validates and reuses the exact durable terminal proof");
    }
}
void adjudication_verified_receiver_successor() {
    AdjudicationFixture f;
    if (!f.ready_verified_receiver()) { std::printf("verified receiver source: %s\n", f.error.c_str()); check(false, "verified original receiver with pending native participants reconstructs"); return; }
    const auto& lineage = *f.request.producers->lineage();
    const auto receiver = std::find_if(lineage.original().resources.begin(), lineage.original().resources.end(), [](const auto& resource) {
        return resource.prepared.size() >= 4 && std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CRP2");
    });
    if (receiver == lineage.original().resources.end()) { check(false, "verified original receive resource exists"); return; }
    const auto history = ControlCleanupReceiveHistory::read(f.request.journal, lineage.original().context.session_id, receiver->id, 0, &f.error);
    const bool other_open = std::any_of(lineage.original().resources.begin(), lineage.original().resources.end(), [](const auto& resource) {
        return resource.disposition == ControlCleanupDisposition::Open;
    });
    if (!history || receiver->disposition != ControlCleanupDisposition::Verified || !history->independently_terminalizable() || !other_open)
        std::printf("verified receiver history: %s, disposition=%u, independent=%u, other-open=%u\n", f.error.c_str(),
            static_cast<unsigned>(receiver->disposition), history && history->independently_terminalizable(), other_open);
    if (history && !history->independently_terminalizable()) for (const auto& resource : lineage.original().resources)
        if (resource.prepared.size() >= 4 && (std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CBP1") ||
            std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CLP1")))
            std::printf("  lineage resource %llu disposition=%u pending=%u ended=%u\n", resource.id,
                static_cast<unsigned>(resource.disposition), resource.effect_pending, lineage.original().ended);
    check(history && receiver->disposition == ControlCleanupDisposition::Verified && history->independently_terminalizable() && other_open,
        "a receiver's exact verified terminal proof remains independently reusable while other original participants are open");
    if (!history || !history->independently_terminalizable()) return;
    auto claim = f.request.journal->claim_adjudication(*f.security, f.grant("verified-receiver-successor"), now, &f.error);
    std::string tree_error;
    const auto tree = claim ? ControlCleanupFileTreeRecovery::allocate(claim, f.security, [] { return now; }, &tree_error) : nullptr;
    const bool complete = tree && tree->reconcile(&tree_error);
    const auto state = tree ? tree->status() : ControlCleanupFileTreeRecoveryStatus{};
    const auto participant = claim ? ControlCleanupAdjudicationClaim::participant_resource_id(
        lineage.original().context.session_id, receiver->id, 3) : 0;
    const auto barrier = std::find_if(lineage.original().resources.begin(), lineage.original().resources.end(), [](const auto& resource) {
        return resource.prepared.size() >= 4 && std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CBP1");
    });
    const auto barrier_participant = claim && barrier != lineage.original().resources.end() ?
        ControlCleanupAdjudicationClaim::participant_resource_id(lineage.original().context.session_id, barrier->id, 4) : 0;
    const auto sessions = f.request.journal->sessions();
    const auto successor = claim ? std::find_if(sessions.begin(), sessions.end(), [&](const auto& session) {
        return session.context.session_id == claim->owner().session_id;
    }) : sessions.end();
    const auto saved = successor == sessions.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
        std::find_if(successor->resources.begin(), successor->resources.end(), [participant](const auto& resource) { return resource.id == participant; });
    const auto saved_barrier = successor == sessions.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
        std::find_if(successor->resources.begin(), successor->resources.end(), [barrier_participant](const auto& resource) { return resource.id == barrier_participant; });
    const auto certificate_id = claim && barrier != lineage.original().resources.end() ? ControlCleanupAdjudicationClaim::participant_resource_id(
        lineage.original().context.session_id, barrier->id, 13) : 0;
    const auto saved_certificate = successor == sessions.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
        std::find_if(successor->resources.begin(), successor->resources.end(), [certificate_id](const auto& resource) { return resource.id == certificate_id; });
    const bool has_certificate = successor != sessions.end() && saved_certificate != successor->resources.end();
    Bytes exit_observation;
    for (const auto& exit : f.request.producers->exits()) if (exit && exit->original() == lineage.original().context)
        exit_observation = adjudication_exit_observation(*exit);
    bool exit_bound = false;
    if (successor != sessions.end() && saved_barrier != successor->resources.end())
        exit_bound = std::search(saved_barrier->retirement_evidence.begin(), saved_barrier->retirement_evidence.end(),
            exit_observation.begin(), exit_observation.end()) != saved_barrier->retirement_evidence.end();
    const Bytes receiver_terminal = successor != sessions.end() && saved != successor->resources.end() ? saved->retirement_evidence : Bytes{};
    if (!complete) {
        std::printf("verified receiver recovery pending=%zu blocked=%zu error=%s detail=%s\n",
            state.pending, state.blocked, state.error.c_str(), tree_error.c_str());
        for (const auto id : state.pending_resources) {
            const auto source_resource = std::find_if(lineage.original().resources.begin(), lineage.original().resources.end(),
                [id](const auto& resource) { return resource.id == id; });
            if (source_resource == lineage.original().resources.end()) continue;
            std::printf(" pending source=%llu tag=%.*s disposition=%u effect_pending=%u\n", id,
                static_cast<int>(std::min<size_t>(4, source_resource->prepared.size())), source_resource->prepared.data(),
                static_cast<unsigned>(source_resource->disposition), source_resource->effect_pending);
        }
    }
    check(tree && complete && state.complete && state.pending == 0 && successor != sessions.end() && saved != successor->resources.end() &&
        saved->disposition == ControlCleanupDisposition::Verified && saved->prepared.size() >= 4 &&
        std::equal(saved->prepared.begin(), saved->prepared.begin() + 4, "CTR2") &&
        saved_barrier != successor->resources.end() && saved_barrier->disposition == ControlCleanupDisposition::Verified &&
        saved_barrier->retirement_evidence.size() > 4 && std::equal(saved_barrier->retirement_evidence.begin(), saved_barrier->retirement_evidence.begin() + 4, "CTE6") && exit_bound,
        "successor recovery terminalizes the receiver and barrier from independently confirmed receiver and producer exit evidence");
    check(has_certificate && saved_certificate->disposition == ControlCleanupDisposition::Verified && saved_certificate->prepared.size() >= 4 &&
        std::equal(saved_certificate->prepared.begin(), saved_certificate->prepared.begin() + 4, "CJR1"),
        "successor receiver proof is linked to its original source by a durable replayable CJR1 certificate");
    std::string rebuild_error;
    const auto rebuilt = claim ? ControlCleanupFileTreeRecovery::allocate(claim, f.security, [] { return now; }, &rebuild_error) : nullptr;
    const bool rebuilt_complete = rebuilt && rebuilt->reconcile(&rebuild_error);
    const auto rebuilt_state = rebuilt ? rebuilt->status() : ControlCleanupFileTreeRecoveryStatus{};
    const auto refreshed = f.request.journal->sessions();
    const auto refreshed_owner = claim ? std::find_if(refreshed.begin(), refreshed.end(), [&](const auto& session) {
        return session.context.session_id == claim->owner().session_id;
    }) : refreshed.end();
    const auto refreshed_resource = refreshed_owner == refreshed.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
        std::find_if(refreshed_owner->resources.begin(), refreshed_owner->resources.end(), [participant](const auto& resource) { return resource.id == participant; });
    check(rebuilt && rebuilt_complete && rebuilt_state.complete && rebuilt_state.pending == 0 && refreshed_owner != refreshed.end() &&
        refreshed_resource != refreshed_owner->resources.end() && refreshed_resource->disposition == ControlCleanupDisposition::Verified &&
        refreshed_resource->retirement_evidence == receiver_terminal,
        "rebuilding the same successor validates and reuses the receiver participant's exact terminal evidence");
}
void adjudication_open_receiver_recovery() {
    AdjudicationFixture f;
    if (!f.ready_open_final_receiver()) { std::printf("open final receiver source: %s\n", f.error.c_str()); check(false, "open final receiver source reconstructs after original worker exit"); return; }
    const auto& lineage = *f.request.producers->lineage();
    const auto receiver = std::find_if(lineage.original().resources.begin(), lineage.original().resources.end(), [](const auto& resource) {
        return resource.prepared.size() >= 4 && std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CRP2");
    });
    if (receiver == lineage.original().resources.end()) { check(false, "open final receiver source exists"); return; }
    const auto history = ControlCleanupReceiveHistory::read(f.request.journal, lineage.original().context.session_id, receiver->id, 0, &f.error);
    const auto payload_history = history ? ControlCleanupFileHistory::read(f.request.producers->lineage(), lineage.original().context.session_id,
        history->checkpoint().binding.file_resource, &f.error) : nullptr;
    check(history && receiver->disposition == ControlCleanupDisposition::Open && history->final_digest_observed() &&
        history->independently_terminalizable() && payload_history && payload_history->publication_attempted() &&
        payload_history->names().size() > 1,
        "recovery recognizes an unretired receiver only after its exact final digest and actual publication history are durable");
    if (!history || !payload_history || !history->independently_terminalizable()) return;
    const auto claim = f.request.journal->claim_adjudication(*f.security, f.grant("open-final-receiver-adjudication"), now, &f.error);
    std::string tree_error;
    const auto tree = claim ? ControlCleanupFileTreeRecovery::allocate(claim, f.security, [] { return now; }, &tree_error) : nullptr;
    const bool complete = tree && tree->reconcile(&tree_error);
    const auto state = tree ? tree->status() : ControlCleanupFileTreeRecoveryStatus{};
    const auto participant = claim ? ControlCleanupAdjudicationClaim::participant_resource_id(
        lineage.original().context.session_id, receiver->id, 3) : 0;
    const auto current = f.request.journal->sessions();
    const auto successor = claim ? std::find_if(current.begin(), current.end(), [&](const auto& session) {
        return session.context == claim->owner();
    }) : current.end();
    const auto saved = successor == current.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
        std::find_if(successor->resources.begin(), successor->resources.end(), [participant](const auto& resource) { return resource.id == participant; });
    Bytes exit_observation;
    for (const auto& exit : f.request.producers->exits()) if (exit && exit->original() == history->context())
        exit_observation = adjudication_exit_observation(*exit);
    if (!complete) std::printf("open receiver recovery pending=%zu blocked=%zu error=%s detail=%s\n",
        state.pending, state.blocked, state.error.c_str(), tree_error.c_str());
    check(tree && complete && state.complete && state.pending == 0 && state.cleaned >= state.native_participants &&
        successor != current.end() && saved != successor->resources.end() && saved->disposition == ControlCleanupDisposition::Verified &&
        saved->retirement_evidence.size() > 4 && std::equal(saved->retirement_evidence.begin(), saved->retirement_evidence.begin() + 4, "CTRE5") &&
        std::search(saved->retirement_evidence.begin(), saved->retirement_evidence.end(), exit_observation.begin(), exit_observation.end()) != saved->retirement_evidence.end(),
        "new worker proves the actual receiver publication and terminal state using its exact original producer exit evidence");
}
void adjudication_multiple_receiver_generations() {
    AdjudicationFixture f;
    if (!f.ready_multiple_final_receivers()) { std::printf("multiple final receiver source: %s\n", f.error.c_str()); check(false, "multiple generation receiver source reconstructs after producer exit"); return; }
    const auto& lineage = *f.request.producers->lineage();
    std::vector<std::shared_ptr<const ControlCleanupReceiveHistory>> histories;
    for (const auto& resource : lineage.original().resources) {
        if (resource.kind != ControlCleanupResourceKind::ClipboardStaging || resource.prepared.size() < 4 ||
            !std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CRP2")) continue;
        const auto history = ControlCleanupReceiveHistory::read(f.request.journal, lineage.original().context.session_id, resource.id, 0, &f.error);
        if (history) histories.push_back(history);
    }
    std::set<std::string> generations;
    std::set<uint32_t> transfers;
    size_t previously_terminal = 0;
    for (const auto& history : histories) {
        generations.insert(history->checkpoint().binding.offer.generation);
        transfers.insert(history->checkpoint().binding.offer.transfer_id);
        previously_terminal += history->independently_terminalizable() &&
            std::any_of(lineage.original().resources.begin(), lineage.original().resources.end(), [&](const auto& resource) {
                return resource.id == history->checkpoint().binding.resource && resource.disposition == ControlCleanupDisposition::Verified;
            });
        const auto payload_history = ControlCleanupFileHistory::read(f.request.producers->lineage(),
            lineage.original().context.session_id, history->checkpoint().binding.file_resource, &f.error);
        if (!payload_history || !payload_history->publication_attempted()) { histories.clear(); break; }
    }
    check(histories.size() == 2 && generations.size() == 2 && transfers.size() == 2 && previously_terminal == 1,
        "same source lineage preserves separate transfer generations and one completed receiver beside one open receiver");
    if (histories.size() != 2) return;
    const auto claim = f.request.journal->claim_adjudication(*f.security, f.grant("multiple-receiver-generations"), now, &f.error);
    std::string tree_error;
    const auto tree = claim ? ControlCleanupFileTreeRecovery::allocate(claim, f.security, [] { return now; }, &tree_error) : nullptr;
    const bool complete = tree && tree->reconcile(&tree_error);
    const auto state = tree ? tree->status() : ControlCleanupFileTreeRecoveryStatus{};
    const auto current = f.request.journal->sessions();
    const auto successor = claim ? std::find_if(current.begin(), current.end(), [&](const auto& session) { return session.context == claim->owner(); }) : current.end();
    bool both_terminal = successor != current.end();
    for (const auto& history : histories) {
        const auto participant = ControlCleanupAdjudicationClaim::participant_resource_id(
            lineage.original().context.session_id, history->checkpoint().binding.resource, 3);
        const auto saved = successor == current.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
            std::find_if(successor->resources.begin(), successor->resources.end(), [participant](const auto& resource) { return resource.id == participant; });
        both_terminal = both_terminal && saved != successor->resources.end() &&
            saved->disposition == ControlCleanupDisposition::Verified && saved->retirement_evidence.size() > 4 &&
            std::equal(saved->retirement_evidence.begin(), saved->retirement_evidence.begin() + 4, "CTRE5");
    }
    check(complete && state.complete && state.pending == 0 && both_terminal,
        "successor recovery settles each receiver generation independently before terminalizing their shared lifetime barrier");
}
void adjudication_borrow_terminal_successor_reuse() {
    AdjudicationFixture f;
    if (!f.ready_predecessor_tree()) {
        std::printf("predecessor tree worker: %s\n", f.error.c_str());
        check(false, "a departed predecessor completes a multi-generation ClipboardStaging tree"); return;
    }
    const auto& lineage = *f.request.producers->lineage();
    const auto predecessor = std::find_if(lineage.sessions().begin(), lineage.sessions().end(), [&](const auto* session) {
        return session->context.session_id == lineage.original().adjudication_session;
    });
    std::map<uint64_t, Bytes> borrow_proofs;
    std::map<std::pair<uint64_t, uint8_t>, Bytes> logical_proofs;
    if (predecessor != lineage.sessions().end()) for (const auto& source_resource : lineage.original().resources) {
        if (source_resource.kind != ControlCleanupResourceKind::ClipboardStaging || source_resource.prepared.size() < 4) continue;
        const bool is_borrow = std::equal(source_resource.prepared.begin(), source_resource.prepared.begin() + 4, "CLP1");
        const bool is_receive = std::equal(source_resource.prepared.begin(), source_resource.prepared.begin() + 4, "CRP2");
        const bool is_barrier = std::equal(source_resource.prepared.begin(), source_resource.prepared.begin() + 4, "CBP1");
        if (!is_borrow && !is_receive && !is_barrier) continue;
        const uint8_t role = is_borrow ? 5 : is_receive ? 3 : 4;
        const auto participant = ControlCleanupAdjudicationClaim::participant_resource_id(
            lineage.original().context.session_id, source_resource.id, role);
        const auto saved = std::find_if((*predecessor)->resources.begin(), (*predecessor)->resources.end(),
            [participant](const auto& resource) { return resource.id == participant; });
        const char* magic = is_borrow ? "CBE4" : is_receive ? "CTRE5" : "CTE6";
        if (saved == (*predecessor)->resources.end() || saved->disposition != ControlCleanupDisposition::Verified ||
            saved->retirement_evidence.size() < 4 || !std::equal(saved->retirement_evidence.begin(), saved->retirement_evidence.begin() + 4, magic)) {
            borrow_proofs.clear(); logical_proofs.clear(); break;
        }
        if (is_borrow) borrow_proofs.emplace(source_resource.id, saved->retirement_evidence);
        else logical_proofs.emplace(std::make_pair(source_resource.id, role), saved->retirement_evidence);
    }
    check(!borrow_proofs.empty() && logical_proofs.size() >= 3,
        "the completed predecessor persists exact receive, barrier and parent-borrow terminal proofs");
    if (borrow_proofs.empty() || logical_proofs.empty()) return;
    const auto before = f.request.journal->store_history(&f.error);
    auto delete_count = [](const std::shared_ptr<const ControlCleanupJournalHistory>& history) {
        size_t count = 0;
        if (history) for (const auto& record : history->records()) if (record.operation.data.size() >= 5 &&
            std::equal(record.operation.data.begin(), record.operation.data.begin() + 4, "AFI1") && record.operation.data[4] == 5) ++count;
        return count;
    };
    const auto deletes_before = delete_count(before);
    const auto claim = f.request.journal->claim_adjudication(*f.security, f.grant("borrow-terminal-successor"), now, &f.error);
    std::string tree_error;
    const auto tree = claim ? ControlCleanupFileTreeRecovery::allocate(claim, f.security, [] { return now; }, &tree_error) : nullptr;
    const bool complete = tree && tree->reconcile(&tree_error);
    if (!complete) {
        const auto state = tree ? tree->status() : ControlCleanupFileTreeRecoveryStatus{};
        std::printf("logical proof successor pending=%zu blocked=%zu error=%s detail=%s\n",
            state.pending, state.blocked, state.error.c_str(), tree_error.c_str());
    }
    const auto current = f.request.journal->sessions();
    const auto successor = claim ? std::find_if(current.begin(), current.end(), [&](const auto& session) { return session.context == claim->owner(); }) : current.end();
    bool exact_reused = successor != current.end();
    for (const auto& [source_resource, proof] : borrow_proofs) {
        const auto participant = ControlCleanupAdjudicationClaim::participant_resource_id(
            lineage.original().context.session_id, source_resource, 5);
        const auto saved = successor == current.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
            std::find_if(successor->resources.begin(), successor->resources.end(), [participant](const auto& resource) { return resource.id == participant; });
        exact_reused = exact_reused && saved != successor->resources.end() && saved->disposition == ControlCleanupDisposition::Verified &&
            saved->retirement_evidence == proof && saved->retirement_evidence.size() >= 4 &&
            std::equal(saved->retirement_evidence.begin(), saved->retirement_evidence.begin() + 4, "CBE4");
    }
    for (const auto& [key, proof] : logical_proofs) {
        const auto participant = ControlCleanupAdjudicationClaim::participant_resource_id(
            lineage.original().context.session_id, key.first, key.second);
        const auto saved = successor == current.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
            std::find_if(successor->resources.begin(), successor->resources.end(), [participant](const auto& resource) { return resource.id == participant; });
        if (saved == successor->resources.end() || saved->disposition != ControlCleanupDisposition::Verified || saved->retirement_evidence != proof)
            std::printf("logical predecessor mismatch source=%llu role=%u found=%u disposition=%u proof-size=%zu expected-size=%zu\n",
                static_cast<unsigned long long>(key.first), static_cast<unsigned>(key.second),
                static_cast<unsigned>(saved != successor->resources.end()), saved != successor->resources.end() ?
                    static_cast<unsigned>(saved->disposition) : 0,
                saved != successor->resources.end() ? saved->retirement_evidence.size() : 0, proof.size());
        exact_reused = exact_reused && saved != successor->resources.end() && saved->disposition == ControlCleanupDisposition::Verified &&
            saved->retirement_evidence == proof;
    }
    const auto after = f.request.journal->store_history(&f.error);
    check(complete && tree->status().complete && exact_reused && delete_count(after) == deletes_before,
        "successor validates and reuses exact receive, barrier and borrow proofs without repeating native Delete");
}
void adjudication_logical_predecessor_mismatch() {
    for (const uint8_t role : {uint8_t{3}, uint8_t{4}}) for (const bool bad_preparation : {false, true}) {
        AdjudicationFixture f;
        if (!f.ready_bad_logical_participant(role, bad_preparation)) {
            std::printf("mismatched logical predecessor role %u preparation=%u: %s\n", role, bad_preparation, f.error.c_str());
            check(false, "a departed predecessor with a forged logical participant reconstructs for validation");
            continue;
        }
        const auto claim = f.request.journal->claim_adjudication(*f.security,
            f.grant("logical-predecessor-mismatch-" + std::to_string(role)), now, &f.error);
        std::string tree_error;
        const auto tree = claim ? ControlCleanupFileTreeRecovery::allocate(claim, f.security, [] { return now; }, &tree_error) : nullptr;
        const bool complete = tree && tree->reconcile(&tree_error);
        const auto state = tree ? tree->status() : ControlCleanupFileTreeRecoveryStatus{};
        check(tree && !complete && !state.complete && state.pending != 0 && state.blocked != 0,
            "successor keeps a receiver/barrier pending when its predecessor preparation or terminal proof conflicts");
    }
}
void adjudication_cancelled_receiver_recovery() {
    AdjudicationFixture f;
    if (!f.ready_cancelled_receiver()) { std::printf("cancelled receiver source: %s\n", f.error.c_str()); check(false, "cancelled receiver reconstructs after its producer exit"); return; }
    const auto& lineage = *f.request.producers->lineage();
    std::shared_ptr<const ControlCleanupReceiveHistory> history;
    for (const auto& resource : lineage.original().resources) if (resource.kind == ControlCleanupResourceKind::ClipboardStaging &&
        resource.prepared.size() >= 4 && std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CRP2")) {
        history = ControlCleanupReceiveHistory::read(f.request.journal, lineage.original().context.session_id, resource.id, 0, &f.error);
        break;
    }
    const auto payload_history = history ? ControlCleanupFileHistory::read(f.request.producers->lineage(),
        lineage.original().context.session_id, history->checkpoint().binding.file_resource, &f.error) : nullptr;
    check(history && history->independently_terminalizable() && !history->final_digest_observed() && payload_history &&
        !payload_history->publication_attempted(), "only an acknowledged non-publication cancellation qualifies for receiver terminal recovery");
    if (!history || !payload_history || !history->independently_terminalizable()) return;
    const auto claim = f.request.journal->claim_adjudication(*f.security, f.grant("cancelled-receiver-recovery"), now, &f.error);
    std::string tree_error;
    const auto tree = claim ? ControlCleanupFileTreeRecovery::allocate(claim, f.security, [] { return now; }, &tree_error) : nullptr;
    const bool complete = tree && tree->reconcile(&tree_error);
    const auto current = f.request.journal->sessions();
    const auto successor = claim ? std::find_if(current.begin(), current.end(), [&](const auto& session) { return session.context == claim->owner(); }) : current.end();
    const auto participant = ControlCleanupAdjudicationClaim::participant_resource_id(
        lineage.original().context.session_id, history->checkpoint().binding.resource, 3);
    const auto saved = successor == current.end() ? std::vector<ControlCleanupResource>::const_iterator{} :
        std::find_if(successor->resources.begin(), successor->resources.end(), [participant](const auto& resource) { return resource.id == participant; });
    check(complete && tree->status().complete && successor != current.end() && saved != successor->resources.end() &&
        saved->disposition == ControlCleanupDisposition::Verified && saved->retirement_evidence.size() > 4 &&
        std::equal(saved->retirement_evidence.begin(), saved->retirement_evidence.begin() + 4, "CTRE5"),
        "successor deletes only the confirmed unpublished partial and terminalizes its cancelled receiver");

    AdjudicationFixture pending_fixture;
    if (!pending_fixture.ready_cancelled_receiver_before_terminal()) {
        check(false, "unconfirmed cancellation source reconstructs without a receiver terminal"); return;
    }
    const auto& pending_lineage = *pending_fixture.request.producers->lineage();
    std::shared_ptr<const ControlCleanupReceiveHistory> pending_history;
    for (const auto& resource : pending_lineage.original().resources) if (resource.kind == ControlCleanupResourceKind::ClipboardStaging &&
        resource.prepared.size() >= 4 && std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CRP2")) {
        pending_history = ControlCleanupReceiveHistory::read(pending_fixture.request.journal,
            pending_lineage.original().context.session_id, resource.id, 0, &pending_fixture.error);
        break;
    }
    const auto pending_claim = pending_fixture.request.journal->claim_adjudication(*pending_fixture.security,
        pending_fixture.grant("unconfirmed-cancelled-receiver"), now, &pending_fixture.error);
    std::string pending_error;
    const auto pending_tree = pending_claim ? ControlCleanupFileTreeRecovery::allocate(
        pending_claim, pending_fixture.security, [] { return now; }, &pending_error) : nullptr;
    const bool pending_complete = pending_tree && pending_tree->reconcile(&pending_error);
    const auto pending_state = pending_tree ? pending_tree->status() : ControlCleanupFileTreeRecoveryStatus{};
    check(pending_history && !pending_history->independently_terminalizable() && !pending_complete &&
        !pending_state.complete && pending_state.pending != 0,
        "producer exit alone cannot promote an unconfirmed cancellation to a terminal receiver proof");
}
void adjudication_scope_replay() {
    AdjudicationFixture f; if (!f.ready(2)) { check(false, "semantic adjudication source opens"); return; }
    const auto grant = f.grant("adjudication-scope-replay");
    const auto claim = f.request.journal->claim_adjudication(*f.security, grant, now, &f.error);
    const auto source = claim ? f.request.journal->store_history(&f.error) : nullptr;
    if (!source || !source->records().back().operation.claim) { check(false, "semantic adjudication frame publishes"); return; }
    const auto& scope = source->records().back().operation.claim->source_sessions;
    for (unsigned mode = 0; mode != 5; ++mode) {
        Scratch copy; const auto root = copy.base / "journal";
        if (!harden_machine_state_directory(root.wstring(), &f.error)) { check(false, "semantic copy is protected"); continue; }
        auto changed = scope;
        if (mode == 1) changed.pop_back();
        if (mode == 2) changed.back() = changed.front();
        if (mode == 3) changed.back() = std::string(32, 'f');
        if (mode == 4) std::reverse(changed.begin(), changed.end());
        bool saved = true;
        for (const auto& entry : source->records()) {
            Bytes raw = entry.frame;
            if (&entry == &source->records().back()) {
                const size_t count_at = raw.size() - 32 - scope.size() * 36 - 4;
                raw.resize(count_at);
                auto u32 = [](Bytes& b, size_t value) { for (unsigned n = 0; n != 4; ++n) b.push_back(static_cast<uint8_t>(value >> (8 * n))); };
                u32(raw, changed.size()); for (const auto& id : changed) { u32(raw, id.size()); raw.insert(raw.end(), id.begin(), id.end()); }
                raw.resize(raw.size() + 32);
                for (unsigned n = 0; n != 4; ++n) raw[44 + n] = static_cast<uint8_t>((raw.size() - 80) >> (8 * n));
                std::array<uint8_t, 32> hash{}; SHA256(raw.data(), raw.size() - 32, hash.data()); std::copy(hash.begin(), hash.end(), raw.end() - 32);
            }
            auto number = std::to_wstring(entry.operation.sequence);
            const auto destination = root / (L"cleanup-" + std::wstring(20 - number.size(), L'0') + number + L".ccj");
            { std::ofstream out(destination, std::ios::binary | std::ios::trunc); out.write(reinterpret_cast<const char*>(raw.data()), raw.size()); saved &= bool(out); }
            saved &= harden_machine_state_file(destination.wstring(), &f.error);
        }
        const auto reader = saved ? ControlCleanupJournal::open(root.wstring(), f.request.owner.store, &f.error) : nullptr;
        check(saved && (mode == 0 ? bool(reader) : !reader),
            "valid outer hashes cannot conceal an omitted/duplicated/substituted/unsorted adjudication participant scope");
    }
    check(claim->current(*f.security, now, &f.error) && f.request.journal->head() == source->head(),
        "semantic rejection rewrites only isolated protected copies and retains the original acknowledged source and claim");
}
