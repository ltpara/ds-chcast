#pragma once
#include "connection_control.h"
#include "chast/host_security.h"
#include "chast/protocol.h"
#include <memory>
#include <vector>

namespace chast::host {
struct ServiceApproval {
    uint64_t id = 0;
    std::string peer_address, device_name;
    SessionMode mode = SessionMode::Desktop;
    PermissionMask permissions = 0;
    bool device_proof = false;
};
struct ServiceNotice {
    uint64_t id = 0;
    std::string text;
    bool incoming = true;
};
struct ServiceRegistrationInfo {
    std::string device_id;
    bool enabled = false;
};
struct ServiceHostInfo {
    std::string device_id, fingerprint;
    // Authenticated broker binding for the current SYSTEM worker. These are
    // identity facts, never native handles or PID-only capabilities.
    std::string runtime_id;
    uint32_t worker_session_id = 0;
    uint32_t worker_pid = 0;
    uint64_t worker_created = 0;
    size_t durable_cleanup_retained = 0;
    size_t durable_cleanup_pending_lineages = 0;
    size_t durable_cleanup_pending_sessions = 0;
    size_t durable_cleanup_pending_resources = 0;
    size_t durable_cleanup_pending_effects = 0;
    size_t durable_cleanup_abandoned_resources = 0;
    bool durable_cleanup_journal_available = false;
    bool durable_cleanup_scan_complete = false;
    bool durable_cleanup_producer_observation_complete = true;
    bool durable_cleanup_producers_exited = false;
    bool durable_cleanup_recovery_ready = false;
    bool durable_cleanup_unknown_effect = false;
    bool durable_cleanup_pid_reuse = false;
    std::string durable_cleanup_recovery_error;
    std::vector<std::string> durable_cleanup_pending_original_sessions;
    HostAuthMode auth_mode = HostAuthMode::Password;
    bool password_configured = false, two_factor_enabled = false;
    bool registration_enabled = false;
};

// Owns a local-only, logon-SID-restricted named pipe in the worker's Windows
// session. start precedes HostServer::start; stop precedes HostServer::stop.
class ServiceControlServer {
public:
    ServiceControlServer();
    ~ServiceControlServer();
    bool start(HostServer& host, std::string* error,
               std::function<ServiceRegistrationInfo()> registration = {});
    void stop();
    ClientApproval approve(const ClientRequest& request);
    void receive_chat(uint64_t id, const std::string& text);
    // An isolated endpoint under the current user's token for existing test
    // harnesses. Production always uses the default constructor/start.
    bool start_for_test(HostServer& host, const std::wstring& pipe, std::string* error,
                        std::function<ServiceRegistrationInfo()> registration = {});
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// The UI never waits on the pipe. Polling and commands run on one bounded-I/O
// thread. UI IDs map to (worker instance, remote ID), including after restart.
class ServiceControlClient {
public:
    ServiceControlClient();
    ~ServiceControlClient();
    void start();
    void start_for_test(const std::wstring& pipe, uint32_t expected_pid);
    void stop();
    ConnectionActions actions();
    bool connected() const;
    std::string status() const;
    ServiceHostInfo information() const;
    std::vector<ServiceApproval> approvals() const;
    bool answer(uint64_t id, bool allow, PermissionMask permissions);
    // Sends a broker-authenticated retry request. The service worker performs
    // the operation against its retained durable owners.
    bool request_cleanup_retry();
    // Returns a nonzero local action ID when queued. The eventual worker
    // result is delivered through take_notices() with the same ID, so callers
    // can distinguish queue acceptance from a published recovery claim.
    uint64_t request_cleanup_adjudication(
        const std::string& original_session, const std::string& password,
        const std::vector<uint8_t>& client_nonce,
        const std::vector<uint8_t>& signed_ticket,
        const std::vector<uint8_t>& host_nonce,
        const std::vector<uint8_t>& ticket_proof,
        PermissionMask permissions = kPermissionFileTransfer | kPermissionClipboard);
    std::vector<ServiceNotice> take_notices();
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
