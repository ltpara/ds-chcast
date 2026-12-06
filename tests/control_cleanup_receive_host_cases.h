// Included in the recovery fixture. The host uses loopback, synthetic media
// and clipboard callbacks, dry-run input and an existing pinned TLS identity.
uint16_t resume_test_port() {
    const SOCKET socket = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP); if (socket == INVALID_SOCKET) return 0;
    sockaddr_in address{}; address.sin_family = AF_INET; address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    uint16_t port = 0; int length = sizeof(address);
    if (!bind(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) &&
        !getsockname(socket, reinterpret_cast<sockaddr*>(&address), &length)) port = ntohs(address.sin_port);
    closesocket(socket); return port;
}
bool wait_resume_host(const std::function<bool()>& read, std::chrono::milliseconds timeout = std::chrono::seconds(8)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
        if (read()) return true;
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}
void resumed_host_flow() {
    std::string identity_error; auto fingerprint = find_stored_identity_fingerprint(IdentityScope::CurrentUser, &identity_error);
    if (fingerprint.empty()) { std::printf("identity: %s\n", identity_error.c_str()); check(false, "host resume requires its pre-existing pinned TLS identity"); return; }
    const auto stored_fingerprint = fingerprint;
    std::transform(fingerprint.begin(), fingerprint.end(), fingerprint.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    // Separate admission/recovery journals let this test exercise the trusted
    // hook without weakening ordinary admission's old-owner refusal. A broker
    // still has to coordinate the machine-wide pending transaction in product.
    for (unsigned scenario = 0; scenario != 5; ++scenario) {
        now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        RecoveryFixture f; const auto admission_root = f.scratch.base / "admission-journal";
        if (!harden_machine_state_directory(admission_root.wstring(), &f.error)) { check(false, "host resume admission journal is isolated and protected"); continue; }
        ControlCleanupContext policy_context; policy_context.store.host_id = "observed-receiver-fixture"; policy_context.revision.fill(9);
        Policy preliminary(f.scratch.base / "policy.json", policy_context); preliminary.write();
        HostServerConfig config; config.dry_run_input = true; use_empty_clipboard(config); host_test::use_media(config);
        config.expected_identity_fingerprint = stored_fingerprint;
        config.settings.bind_address = "127.0.0.1"; config.settings.port = resume_test_port(); config.settings.carrier = config.settings.tunnel = false;
        config.settings.max_viewers = scenario == 1 ? 2 : 1;
        config.settings.keep_awake = config.settings.remove_wallpaper = config.settings.allow_input = false;
        config.settings.allow_audio = config.settings.allow_microphone = config.settings.allow_restart = config.settings.allow_block_input = false;
        config.settings.allow_file_transfer = config.settings.allow_clipboard = true;
        config.settings.auth_mode = HostAuthMode::Password; config.settings.password_hash = hash_password("recovery-password");
        config.settings.tunnel_id = policy_context.store.host_id; config.settings.policy_state = preliminary.path.string();
        config.settings.access_issuer = preliminary.value.issuer; config.settings.access_kid = preliminary.value.key_id;
        Bytes key; ticket_test::ed25519_public_key(ticket_test::sequential_seed(0), &key); config.settings.access_public_key = encode_ticket_base64url(key);
        const auto receive_root = f.scratch.base / "producer" / "resources"; config.settings.file_receive_directory = chast_test_receive::utf8_original(receive_root);
        config.settings.audit_spool = (f.scratch.base / "audit.jsonl").string();
        std::shared_ptr<ControlCleanupJournal> admission_journal; std::shared_ptr<ControlCleanupCoordinator> coordinator;
        config.cleanup_coordinator_factory = [&](const auto& identity, auto* error) {
            admission_journal = ControlCleanupJournal::open(admission_root.wstring(), identity, error);
            if (admission_journal) coordinator = std::make_shared<ControlCleanupCoordinator>(admission_journal); return coordinator;
        };
        std::atomic<std::shared_ptr<ControlCleanupReceiveResume>> owner; std::atomic<unsigned> factories{0};
        config.file_receive_resume_factory = [&](const ControlCleanupContext& actual, const FileReceiveOptions& options, bool clipboard, std::string* error) -> std::shared_ptr<IResumedFileReceive> {
            ++factories;
            if (scenario == 3) { if (error) *error = "trusted recovery denied this offer"; return {}; }
            if (clipboard || options.transfer_id != f.request.offer.transfer_id) { if (error) *error = "unexpected recovery offer"; return {}; }
            auto request = f.request; request.owner = actual; request.owner.runtime_id = generate_control_cleanup_id(); request.owner.session_id = generate_control_cleanup_id();
            if (scenario == 2) ++request.owner.connection_id;
            auto h = hello(request, "host-prefix-verifier");
            const auto grant = f.security->authorize_receive_recovery(request, h.value, "127.0.0.1:48010", now, &h.ticket, error);
            const auto claim = grant ? f.request.journal->claim_receive_recovery(*f.security, grant, now, error) : nullptr;
            auto verifier = claim ? ControlCleanupReceiveVerification::allocate(claim, f.security, [] { return now; }, error) : nullptr;
            if (!verifier || !verifier->run(error) || !verifier->cleanup(error)) return {};
            request.owner.runtime_id = generate_control_cleanup_id(); request.owner.session_id = generate_control_cleanup_id();
            h = hello(request, "host-writable-successor");
            const auto resumed = f.security->authorize_receive_resume(verifier, request.owner, h.value, "127.0.0.1:48010", now, &h.ticket, error);
            const auto successor = resumed ? f.request.journal->claim_receive_resume(*f.security, resumed, now, error) : nullptr;
            auto result = successor ? ControlCleanupReceiveResume::allocate(successor, f.security, [] { return now; }, error) : nullptr;
            owner.store(result); return result;
        };
        config.log = [](const std::string& value) { std::printf("host-resume: %s\n", value.c_str()); };
        config.first_client_timeout_ms = 0; config.serve_once = false;
        const auto port = config.settings.port;
        auto host = HostServer::create(std::move(config), &f.error);
        if (!host || !f.ready({}, {policy_context.store.host_id, fingerprint, {}})) {
            std::printf("host fixture: %s\n", f.error.c_str()); check(false, "host and exact original producer initialize"); continue;
        }
        { std::ofstream out(original_body(f), std::ios::binary | std::ios::app); out << "tail"; }
        host->start();
        if (!wait_resume_host([&] { return host->status().state == HostState::Listening; })) { check(false, "actual host resume listener starts"); host->stop(); continue; }
        auto h = hello(f.request, "host-resume-viewer", scenario == 4 ? kPermissionFileTransfer : permissions);
        QuicClientConfig client; client.host = "127.0.0.1"; client.port = port; client.pinned_fingerprint = fingerprint;
        client.password = "recovery-password"; client.session_mode = SessionMode::Desktop; client.requested_permissions = permissions;
        client.access_ticket = h.ticket.signed_ticket; const auto seed = ticket_test::sequential_seed(0x80); client.access_ticket_key.assign(seed.begin(), seed.end());
        auto viewer = QuicSession::create_client(client, &f.error); ServerInfo info;
        if (!viewer || !viewer->connect(std::chrono::seconds(8)).ok() || !viewer->handshake(info, std::chrono::seconds(8)).ok()) {
            std::printf("host handshake: %s\n", f.error.c_str()); check(false, "actual v2 signed viewer connects to durable host"); host->stop(); continue;
        }
        FileOffer offer; offer.transfer_id = f.request.offer.transfer_id; offer.name = resumed_options(f).name; offer.size = payload.size(); offer.sha256 = f.request.offer.digest; offer.resume = true;
        offer.relative_path = original_body(f).parent_path().lexically_relative(receive_root).generic_string();
        FileAnswer answer;
        const bool answered = viewer->offer_file(offer).ok() && wait_resume_host([&] { return viewer->take_file_answer(answer); }, std::chrono::seconds(12));
        if (!answered) { check(false, "actual host replies to resumed file offer"); host->stop(); continue; }
        const auto native_owner = owner.load();
        if (scenario >= 2) {
            check(answer.code == FileCode::Refused && !answer.reason.empty() && std::filesystem::file_size(original_body(f)) == 17 && !std::filesystem::exists(final_body(f)) &&
                factories.load() == (scenario == 4 ? 0u : 1u), "host rejects another connection, trusted denial or missing current capability without legacy resume fallback or truncation");
            check(!native_owner || native_owner->cleaned(), "host retains and settles a refused sealed participant's own resources");
        } else {
            check(answer.code == FileCode::Ok && answer.resume_offset == 13 && factories.load() == 1 && native_owner && native_owner->context().connection_id == host->status().connection_id,
                "actual single/multiple-viewer host binds a fresh sealed owner to the actual durable signed connection and confirmed offset");
            const auto native_checkpoint = [&] {
                const auto sessions = f.request.journal->sessions();
                for (const auto& session : sessions) if (native_owner && session.context == native_owner->context()) for (const auto& resource : session.resources)
                    if (resource.id == ControlCleanupReceiveResumeClaim::resource_id && resource.effect_intent.size() >= 4 &&
                        std::equal(resource.effect_intent.begin(), resource.effect_intent.begin() + 4, "CRK2") && !resource.effect_pending) return true;
                return false;
            };
            check(viewer->send_file_data(offer.transfer_id, reinterpret_cast<const uint8_t*>(payload.data() + 13), 3).ok() && wait_resume_host(native_checkpoint),
                "actual host upload confirms the new native checkpoint before accepting the next suffix");
            FileResult result;
            check(viewer->send_file_data(offer.transfer_id, reinterpret_cast<const uint8_t*>(payload.data() + 16), payload.size() - 16).ok() &&
                viewer->finish_file_upload(offer.transfer_id).ok() && wait_resume_host([&] { return viewer->take_file_result(result); }) && result.code == FileCode::Ok &&
                native_owner && native_owner->published() && native_owner->cleaned() && std::filesystem::exists(final_body(f)), "real QUIC suffix and FIN succeed only after full digest, native Rename, CRF3 and independent cleanup");
        }
        viewer.reset(); host->stop(); host.reset();
        check(wait_resume_host([&] { coordinator->retry(); return coordinator->retained() == 0; }), "durable host connection retires its own transport/resource scope");
        const auto sessions = f.request.journal->sessions(); const auto old = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == f.request.history->context(); });
        check(old != sessions.end() && old->outstanding() && !old->ended, "host resume hook preserves original-tree pending state and does not impersonate machine-wide recovery adjudication");
    }
}
