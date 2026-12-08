// Package api exposes registration and lookup over HTTP. It is deliberately
// small: the rendezvous and relay data planes never block on HTTP, and a
// reverse proxy can add TLS without the Go process knowing about it.
//
// Registration mirrors RustDesk's RegisterPk: a host proves possession of the
// private key for the public key it wants bound to its ID, and the server
// answers with a server-signed binding that viewers can verify. The binding is
// permanent; a lease only controls whether the host is currently reachable.
package api

import (
	"crypto/subtle"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log/slog"
	"net"
	"net/http"
	"sort"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"time"

	"github.com/ltpara/ds-chcast/server/internal/abuse"
	"github.com/ltpara/ds-chcast/server/internal/account"
	"github.com/ltpara/ds-chcast/server/internal/acl"
	"github.com/ltpara/ds-chcast/server/internal/authlimit"
	"github.com/ltpara/ds-chcast/server/internal/configpush"
	"github.com/ltpara/ds-chcast/server/internal/dbmetric"
	"github.com/ltpara/ds-chcast/server/internal/geoip"
	"github.com/ltpara/ds-chcast/server/internal/identity"
	"github.com/ltpara/ds-chcast/server/internal/ipchange"
	"github.com/ltpara/ds-chcast/server/internal/lanmask"
	"github.com/ltpara/ds-chcast/server/internal/ldapauth"
	"github.com/ltpara/ds-chcast/server/internal/oidc"
	"github.com/ltpara/ds-chcast/server/internal/punchlog"
	"github.com/ltpara/ds-chcast/server/internal/ratelimit"
	"github.com/ltpara/ds-chcast/server/internal/recordings"
	"github.com/ltpara/ds-chcast/server/internal/registry"
	"github.com/ltpara/ds-chcast/server/internal/relay"
	"github.com/ltpara/ds-chcast/server/internal/relayaddr"
	"github.com/ltpara/ds-chcast/server/internal/relaypool"
	"github.com/ltpara/ds-chcast/server/internal/software"
	"github.com/ltpara/ds-chcast/server/internal/tracing"
	"github.com/ltpara/ds-chcast/server/internal/wake"
	"github.com/ltpara/ds-chcast/server/internal/webadmin"
	"github.com/ltpara/ds-chcast/server/internal/wol"
)

const (
	maxBody = 4096
	maxSkew = 2 * time.Minute
	apiVer  = "chast-server/1"
)

type Config struct {
	Registry *registry.Registry
	Relay    *relay.Manager
	// Identity signs host bindings. Without it responses omit the binding,
	// which leaves viewers unable to verify which key belongs to an ID.
	Identity *identity.Server
	// Advertised public endpoint of the rendezvous UDP port, already joined.
	PunchAddr string
	// PunchAddrV6 is the explicit IPv6 rendezvous endpoint. When empty, the
	// server derives one from the address a registration arrived on, which is
	// correct for a directly reachable dual-stack server.
	PunchAddrV6 string
	// TCPPunchAddr is the advertised TCP punch coordination endpoint. Empty
	// leaves the TCP fallback unavailable; looking up a host through a
	// relay-only server also omits it.
	TCPPunchAddr string
	// HostControlLinked reports an authenticated TCP rendezvous connection.
	HostControlLinked func(string) bool
	// Hostname or IP advertised for relay ports.
	RelayHost string
	// ServerKey is the deployment's management credential: it signs hosts in to
	// the console, authorizes registration and host audit, and is accepted as
	// the fallback for the two role keys below.
	ServerKey string
	// LinkKey authorizes viewer lookups only. It is the credential an operator
	// hands to ordinary users, so it must never open registration, host audit,
	// the console or metrics. Empty keeps the old server-key behavior.
	LinkKey string
	// HostKey authorizes host registration and host-signed audit reports. It is
	// kept on controlled machines instead of the management key. Empty keeps
	// the old server-key behavior.
	HostKey string
	// AccessIssuer signs short-lived device access tickets. It is deliberately
	// separate from the management and host keys so a compromised console
	// credential cannot mint host access. Nil disables the ticket endpoint.
	AccessIssuer *acl.Issuer
	TTL          time.Duration
	// RelayOnly hides direct candidates from lookups, mirroring RustDesk's
	// ALWAYS_USE_RELAY: viewers can still reach the host through the relay or
	// the shared carrier, but never punch. The admin console flips it at
	// runtime, so lookups read the current value instead of a startup copy.
	RelayOnly *atomic.Bool
	// LANMask classifies observed peer addresses like hbbs's -m. A LAN host and
	// a WAN viewer (or the reverse) are reported as symmetric so both sides
	// start on the relay. Nil disables the rule.
	LANMask *lanmask.Mask
	// LANLocalIP is the local address of this server's relay handed to a LAN
	// peer. It only applies to leases on the local manager, never to a
	// standalone relay node, whose own host stays advertised.
	LANLocalIP string
	// WakeRelays maps target IDs to operator-approved relay IDs. Missing or
	// empty entries disable server-relayed wake for that target.
	WakeRelays map[string][]string
	// Blocker throttles registration attempts per IP. Nil disables it.
	Blocker *abuse.Blocker
	// RegisterThrottle rejects repeated signed registrations of one host id in
	// a short burst, mirroring hbbs's per-peer TOO_FREQUENT answer. It runs
	// after signature checks, so an unauthenticated caller cannot spend an
	// id's budget. Nil disables it.
	RegisterThrottle *abuse.IDWindow
	// PunchLog backs the admin punch-request listing; nil disables exposure.
	PunchLog *punchlog.Log
	// IPChanges audits short-lived public address changes. Nil disables it.
	IPChanges *ipchange.Tracker
	// RelayAddrs rotates the advertised relay hosts. Nil keeps RelayHost.
	RelayAddrs *relayaddr.List
	// RelayExtra lists additional relay hosts that reach the same relay
	// instance, such as its IPv6 address. They are advertised alongside the
	// rotated primary but never chosen as the primary themselves, so the
	// carrier endpoint and lease stay on the configured rotation.
	RelayExtra []string
	// CarrierV6Host is the advertised IPv6 host of the local shared carrier.
	// It is only used when the local relay also listens for IPv6 carrier
	// connections, and is handed out as carrier_v6 alongside the IPv4 endpoint.
	CarrierV6Host string
	// RelayPool provisions leases on standalone relay nodes. Nil keeps every
	// host on the local relay manager.
	RelayPool *relaypool.Pool
	Logger    *slog.Logger
	// Limiter caps HTTP requests per client IP. Nil or disabled means no cap.
	Limiter *ratelimit.Limiter
	// LoginLimiter locks a username+IP out after repeated wrong passwords.
	// Nil or disabled leaves login attempts uncounted beyond Limiter.
	LoginLimiter *authlimit.Limiter
	// ProxyHeader names the header carrying the client address when the API
	// sits behind a trusted proxy (for example X-Forwarded-For). Empty means
	// the TCP peer address is used.
	ProxyHeader string
	// GeoIP labels client addresses for login audit, session lists and relay
	// region selection. It is usually a *geoip.Reloader so the console can swap
	// the table at runtime. Nil leaves locations empty, so only IPs are
	// recorded.
	GeoIP geoip.Table
	// TLS reports whether clients reach this API over HTTPS.
	TLS bool
	// PunchReadBuffer is the kernel-reported SO_RCVBUF of the rendezvous
	// socket. Zero means the system default or an unreadable value.
	PunchReadBuffer int
	// RequireHostMetadata rejects registrations that do not carry a signed
	// hostname/platform/version report. It is off by default so hosts running
	// an older agent still register.
	RequireHostMetadata bool
	// SoftwareVersion and SoftwareURL advertise a client/host update the same
	// way hbbs answers SoftwareUpdate. Both empty disables the notice.
	SoftwareVersion string
	SoftwareURL     string
	// SoftwareDir publishes release files at GET /software/{name}. Empty
	// disables the download route; it is independent of the advertised notice.
	SoftwareDir string
	// SoftwareSHA256, SoftwareSize and SoftwareSignature bind the advertised
	// artifact. They are only set when the notice points at a hosted file, so
	// clients can verify the download against the pinned server key.
	SoftwareSHA256    string
	SoftwareSize      int64
	SoftwareSignature string
	// SoftwarePublisherKeyID and SoftwarePublisherSignature carry the
	// publisher's detached signature over the same release. They are set only
	// when the operator pinned a publisher key and the hosted sidecar verified
	// at startup.
	SoftwarePublisherKeyID     string
	SoftwarePublisherSignature string
	// Accounts backs user login and the per-user address book. Nil means the
	// server runs without persistent state, so those routes report 503.
	Accounts *account.Store
	// Recordings archives viewer recordings uploaded to accounts. Nil leaves
	// the archive routes at 503; the archive shares the account database for
	// metadata and owns the files on disk.
	Recordings *recordings.Archive
	// WebAuthnRPID and WebAuthnOrigins enable security-key registration and
	// login. Both must be set; origins are the exact scheme://host[:port]
	// values a client may report in clientDataJSON.
	WebAuthnRPID    string
	WebAuthnOrigins []string
	// OIDC enables viewer single sign-on. Nil leaves the OIDC routes at 503.
	OIDC *oidc.Provider
	// LDAP enables directory login. When set, a login that no local password
	// matches is retried through the directory, and an account linked to a
	// directory entry skips the local password entirely, so a directory-side
	// disable takes effect on the next login. Nil disables the directory.
	LDAP *ldapauth.Authenticator
	// LDAPAutoCreate links a first-time directory user to a new account. It
	// only applies when LDAP is set.
	LDAPAutoCreate bool
	// Mailer delivers password-reset messages. Nil disables self-service
	// recovery, while other account routes keep working.
	Mailer Mailer
	// InvitationURL is an optional public page used in invitation emails. The
	// one-time code remains present in the message when this is empty.
	InvitationURL string
	InvitationTTL time.Duration
	// AlarmQueue accepts newly persisted security alarms for asynchronous
	// notification. Nil leaves notifications disabled.
	AlarmQueue AlarmQueue
	// SMS delivers password-reset codes through an HTTP gateway. Nil disables
	// SMS recovery.
	SMS SMSer
	// RecoveryURL is the page a reset link points at. It is optional: the mail
	// always contains the token itself. RecoveryTTL bounds how long a token
	// stays usable and defaults to 30 minutes. SMSTTL bounds an SMS code and
	// defaults to 10 minutes.
	RecoveryURL string
	RecoveryTTL time.Duration
	SMSTTL      time.Duration
	// Rendezvous pushes an alternate rendezvous server list to hosts and
	// viewers, the equivalent of RustDesk's ConfigUpdate. Nil disables it.
	Rendezvous *configpush.Config
	// Tracer exports one span per HTTP request. Nil disables tracing.
	Tracer *tracing.Tracer
}

type server struct {
	cfg     Config
	started time.Time

	mu              sync.Mutex
	requests        map[string]uint64
	durationSum     map[string]float64
	durationCount   map[string]uint64
	durationBuckets map[string][]uint64
	rateLimited     uint64
	// relayLeaseMissing counts registrations that stayed online without a
	// relay lease because every local port was held by another host.
	relayLeaseMissing uint64
	inFlight          atomic.Int64

	recoveryMu   sync.Mutex
	recoveryLast map[string]time.Time

	oidcMu      sync.Mutex
	oidcPending map[string]*oidcLoginState

	accessIssuer *acl.Issuer
	ticketReplay *acl.ReplayGuard
	eventHub     *hostEventHub
	// controlPolicies caches signed CRP1 snapshots by host and serial.
	controlPolicies controlPolicyCache

	wake *wake.Broker
}

// httpDurationBuckets are the Prometheus histogram bounds in seconds. The
// +Inf bucket is the request count, so it is not stored separately.
var httpDurationBuckets = []float64{
	0.001, 0.0025, 0.005, 0.01, 0.025, 0.05, 0.1, 0.25, 0.5, 1, 2.5, 5, 10,
}

func New(cfg Config) http.Handler {
	if cfg.Logger == nil {
		cfg.Logger = slog.Default()
	}
	if cfg.TTL <= 0 {
		cfg.TTL = 60 * time.Second
	}
	if cfg.RecoveryTTL <= 0 {
		cfg.RecoveryTTL = 30 * time.Minute
	}
	if cfg.InvitationTTL <= 0 {
		cfg.InvitationTTL = 7 * 24 * time.Hour
	}
	if cfg.SMSTTL <= 0 {
		cfg.SMSTTL = 10 * time.Minute
	}
	s := &server{
		cfg:             cfg,
		started:         time.Now(),
		oidcPending:     make(map[string]*oidcLoginState),
		requests:        make(map[string]uint64),
		durationSum:     make(map[string]float64),
		durationCount:   make(map[string]uint64),
		durationBuckets: make(map[string][]uint64),
		recoveryLast:    make(map[string]time.Time),
		wake:            wake.New(wake.DefaultTTL, wake.DefaultCooldown, wake.DefaultMaxJobs),
		eventHub:        newHostEventHub(),
	}
	if cfg.AccessIssuer != nil {
		s.accessIssuer = cfg.AccessIssuer
		s.ticketReplay = acl.NewReplayGuard(4096)
	}
	if cfg.Accounts != nil {
		// Committed role-policy changes wake only the affected hosts' v2 long
		// polls. Other servers sharing the database are covered by the probe.
		cfg.Accounts.OnControlRolePolicyChange(s.eventHub.wakeControl)
	}
	mux := http.NewServeMux()
	mux.HandleFunc("POST /v1/hosts", s.register)
	mux.HandleFunc("GET /v1/hosts", s.lookupBatch)
	mux.HandleFunc("GET /v1/hosts/{id}", s.lookup)
	mux.HandleFunc("GET /v1/identities", s.listIdentities)
	mux.HandleFunc("DELETE /v1/hosts/{id}", s.unregister)
	mux.HandleFunc("DELETE /v1/identities/{id}", s.resetIdentity)
	mux.HandleFunc("PATCH /v1/identities/{id}", s.updateIdentity)
	mux.HandleFunc("POST /v1/identities/bulk", s.bulkDevices)
	mux.HandleFunc("POST /v1/account/login", s.login)
	mux.HandleFunc("POST /v1/account/login-device-challenge", s.createLoginDeviceChallenge)
	mux.HandleFunc("POST /v1/account/login/sms", s.requestLoginSMSCode)
	mux.HandleFunc("POST /v1/account/login/email", s.requestLoginEmailCode)
	mux.HandleFunc("POST /v1/account/login/webauthn/begin", s.beginWebAuthnLogin)
	mux.HandleFunc("POST /v1/account/login/webauthn/finish", s.finishWebAuthnLogin)
	mux.HandleFunc("POST /v1/account/login/webauthn/passwordless/begin", s.beginWebAuthnPasswordlessLogin)
	mux.HandleFunc("POST /v1/account/login/webauthn/passwordless/finish", s.finishWebAuthnPasswordlessLogin)
	mux.HandleFunc("POST /v1/account/webauthn/register/begin", s.beginWebAuthnRegistration)
	mux.HandleFunc("POST /v1/account/webauthn/register/finish", s.finishWebAuthnRegistration)
	mux.HandleFunc("GET /v1/account/oidc", s.oidcStatus)
	mux.HandleFunc("POST /v1/account/oidc/begin", s.oidcBegin)
	mux.HandleFunc("GET /v1/account/oidc/callback", s.oidcCallback)
	mux.HandleFunc("POST /v1/account/oidc/poll", s.oidcPoll)
	mux.HandleFunc("GET /v1/account/webauthn/credentials", s.listWebAuthnCredentials)
	mux.HandleFunc("POST /v1/account/webauthn/credentials/remove", s.removeWebAuthnCredential)
	mux.HandleFunc("POST /v1/account/refresh", s.refresh)
	mux.HandleFunc("POST /v1/account/logout", s.logout)
	mux.HandleFunc("GET /v1/account", s.accountInfo)
	mux.HandleFunc("GET /v1/account/login-devices", s.listLoginDevices)
	mux.HandleFunc("PUT /v1/account/login-devices/policy", s.setLoginDevicePolicy)
	mux.HandleFunc("DELETE /v1/account/login-devices/{id}", s.revokeLoginDevice)
	mux.HandleFunc("PUT /v1/account/alarm-email-preference", s.setAlarmEmailPreference)
	mux.HandleFunc("POST /v1/account/email", s.changeAccountEmail)
	mux.HandleFunc("POST /v1/account/email/verify", s.requestAccountEmailVerification)
	mux.HandleFunc("POST /v1/account/email/verify/confirm", s.confirmAccountEmailVerification)
	mux.HandleFunc("POST /v1/account/phone", s.changeAccountPhone)
	mux.HandleFunc("POST /v1/account/password", s.changeAccountPassword)
	mux.HandleFunc("POST /v1/account/recover", s.requestPasswordRecovery)
	mux.HandleFunc("POST /v1/account/recover/complete", s.completePasswordRecovery)
	mux.HandleFunc("POST /v1/account/recover/sms", s.requestSMSPasswordRecovery)
	mux.HandleFunc("POST /v1/account/recover/sms/complete", s.completeSMSPasswordRecovery)
	mux.HandleFunc("POST /v1/account/2fa/start", s.startAccountTwoFactor)
	mux.HandleFunc("POST /v1/account/2fa/enable", s.enableAccountTwoFactor)
	mux.HandleFunc("POST /v1/account/2fa/disable", s.disableAccountTwoFactor)
	mux.HandleFunc("POST /v1/account/2fa/recovery", s.generateAccountRecoveryCodes)
	mux.HandleFunc("GET /v1/account/sessions", s.accountSessions)
	mux.HandleFunc("POST /v1/account/sessions/revoke-others", s.revokeOtherAccountSessions)
	mux.HandleFunc("PATCH /v1/account/sessions/{id}", s.renameAccountSession)
	mux.HandleFunc("DELETE /v1/account/sessions/{id}", s.revokeAccountSession)
	mux.HandleFunc("GET /v1/addressbook", s.addressBook)
	mux.HandleFunc("GET /v1/addressbook/grants", s.addressBookGrants)
	mux.HandleFunc("POST /v1/addressbook/grants", s.shareAddressBook)
	mux.HandleFunc("DELETE /v1/addressbook/grants/{username}", s.unshareAddressBook)
	mux.HandleFunc("DELETE /v1/addressbook/grants/targets", s.unshareAddressBookTarget)
	mux.HandleFunc("GET /v1/addressbook/groups/export", s.exportAddressBookGroups)
	mux.HandleFunc("POST /v1/addressbook/groups/import", s.importAddressBookGroups)
	mux.HandleFunc("GET /v1/addressbook/shared", s.sharedAddressBooks)
	mux.HandleFunc("GET /v1/addressbook/shared/{owner}/grants", s.sharedAddressBookGrants)
	mux.HandleFunc("POST /v1/addressbook/shared/{owner}/grants", s.shareSharedAddressBook)
	mux.HandleFunc("DELETE /v1/addressbook/shared/{owner}/grants/{username}", s.unshareSharedAddressBook)
	mux.HandleFunc("PATCH /v1/addressbook/shared/{owner}/peers/{id}", s.updateSharedAddressBookPeer)
	mux.HandleFunc("DELETE /v1/addressbook/shared/{owner}/peers/{id}", s.deleteSharedAddressBookPeer)
	mux.HandleFunc("POST /v1/addressbook/shared/{owner}/peers", s.addSharedAddressBookPeer)
	mux.HandleFunc("POST /v1/addressbook/peers/bulk-move", s.bulkMoveAddressBookPeers)
	mux.HandleFunc("PATCH /v1/addressbook/peers/{id}", s.updateAddressBookPeer)
	mux.HandleFunc("DELETE /v1/addressbook/peers/{id}", s.deleteAddressBookPeer)
	mux.HandleFunc("GET /v1/addressbook/trash", s.addressBookTrash)
	mux.HandleFunc("DELETE /v1/addressbook/trash", s.emptyAddressBookTrash)
	mux.HandleFunc("POST /v1/addressbook/trash/{id}/restore", s.restoreAddressBookPeer)
	mux.HandleFunc("DELETE /v1/addressbook/trash/{id}", s.purgeAddressBookPeer)
	mux.HandleFunc("PATCH /v1/addressbook/groups/{id}", s.updateAddressBookGroup)
	mux.HandleFunc("DELETE /v1/addressbook/groups/{id}", s.deleteAddressBookGroup)
	mux.HandleFunc("GET /v1/server", s.serverInfo)
	mux.HandleFunc("GET /healthz", s.health)
	mux.Handle("GET "+webadmin.Prefix, webadmin.Handler())
	mux.HandleFunc("GET /admin", func(w http.ResponseWriter, r *http.Request) {
		http.Redirect(w, r, webadmin.Prefix, http.StatusMovedPermanently)
	})
	if cfg.SoftwareDir != "" {
		mux.Handle("GET "+software.RoutePrefix+"{name}", software.Handler(cfg.SoftwareDir))
	}
	mux.HandleFunc("GET /v1/stats", s.stats)
	mux.HandleFunc("GET /v1/audit", s.auditLog)
	mux.HandleFunc("GET /v1/alarms", s.alarmLog)
	mux.HandleFunc("GET /v1/audit/connections", s.auditConnections)
	mux.HandleFunc("POST /v1/account/connections", s.recordAccountConnection)
	mux.HandleFunc("GET /v1/account/connections", s.accountConnections)
	mux.HandleFunc("POST /v1/account/recordings", s.uploadRecording)
	mux.HandleFunc("GET /v1/account/recordings", s.accountRecordings)
	mux.HandleFunc("POST /v1/account/recordings/uploads", s.beginRecordingUpload)
	mux.HandleFunc("GET /v1/account/recordings/uploads/{id}", s.recordingUploadStatus)
	mux.HandleFunc("PATCH /v1/account/recordings/uploads/{id}", s.appendRecordingUpload)
	mux.HandleFunc("POST /v1/account/recordings/uploads/{id}/complete", s.completeRecordingUpload)
	mux.HandleFunc("DELETE /v1/account/recordings/uploads/{id}", s.deleteRecordingUpload)
	mux.HandleFunc("GET /v1/account/recordings/{id}", s.downloadRecording)
	mux.HandleFunc("DELETE /v1/account/recordings/{id}", s.deleteRecording)
	mux.HandleFunc("GET /v1/recordings", s.consoleRecordings)
	mux.HandleFunc("GET /v1/recordings/{id}", s.consoleDownloadRecording)
	mux.HandleFunc("DELETE /v1/recordings/{id}", s.consoleDeleteRecording)
	mux.HandleFunc("GET /v1/audit/file-transfers", s.auditFileTransfers)
	mux.HandleFunc("POST /v1/account/file-transfers", s.recordAccountFileTransfer)
	mux.HandleFunc("POST /v1/account/file-transfers/batch", s.recordAccountFileTransferBatch)
	mux.HandleFunc("GET /v1/account/file-transfers", s.accountFileTransfers)
	mux.HandleFunc("POST /v1/hosts/{id}/audit", s.recordHostAudit)
	mux.HandleFunc("POST /v1/hosts/{id}/recordings/uploads", s.beginHostRecordingUpload)
	mux.HandleFunc("GET /v1/hosts/{id}/recordings/uploads/{upload}", s.hostRecordingUploadStatus)
	mux.HandleFunc("PATCH /v1/hosts/{id}/recordings/uploads/{upload}", s.appendHostRecordingUpload)
	mux.HandleFunc("POST /v1/hosts/{id}/recordings/uploads/{upload}/complete", s.completeHostRecordingUpload)
	mux.HandleFunc("DELETE /v1/hosts/{id}/recordings/uploads/{upload}", s.deleteHostRecordingUpload)
	mux.HandleFunc("GET /v1/hosts/{id}/events", s.hostEvents)
	mux.HandleFunc("POST /v1/hosts/{id}/wake", s.wakeHost)
	mux.HandleFunc("GET /v1/access-kids", s.listRevokedAccessKids)
	mux.HandleFunc("POST /v1/access-kids", s.revokeAccessKid)
	mux.HandleFunc("GET /v1/api-tokens", s.listAPITokens)
	mux.HandleFunc("POST /v1/api-tokens", s.createAPIToken)
	mux.HandleFunc("DELETE /v1/api-tokens/{id}", s.revokeAPIToken)
	mux.HandleFunc("GET /v1/admin-roles", s.listAdminRoles)
	mux.HandleFunc("GET /v1/control-roles", s.listControlRoles)
	mux.HandleFunc("POST /v1/control-roles", s.createControlRole)
	mux.HandleFunc("GET /v1/control-roles/{id}", s.getControlRole)
	mux.HandleFunc("PUT /v1/control-roles/{id}", s.updateControlRole)
	mux.HandleFunc("DELETE /v1/control-roles/{id}", s.deleteControlRole)
	mux.HandleFunc("GET /v1/control-role-bindings", s.listControlRoleBindings)
	mux.HandleFunc("POST /v1/control-role-bindings", s.createControlRoleBinding)
	mux.HandleFunc("DELETE /v1/control-role-bindings/{id}", s.deleteControlRoleBinding)
	mux.HandleFunc("GET /v1/control-role-group-bindings", s.listControlRoleGroupBindings)
	mux.HandleFunc("POST /v1/control-role-group-bindings", s.createControlRoleGroupBinding)
	mux.HandleFunc("DELETE /v1/control-role-group-bindings/{id}", s.deleteControlRoleGroupBinding)
	mux.HandleFunc("GET /v1/control-role-receipts", s.listControlRoleReceipts)
	mux.HandleFunc("GET /v1/account/hosts/{peer}/control-role-receipt", s.getOwnControlRoleReceipt)
	mux.HandleFunc("POST /v1/hosts/{peer}/control-role/receipt", s.reportControlRoleReceipt)
	mux.HandleFunc("POST /v1/admin-roles", s.createAdminRole)
	mux.HandleFunc("GET /v1/admin-roles/{id}", s.getAdminRole)
	mux.HandleFunc("PUT /v1/admin-roles/{id}", s.updateAdminRole)
	mux.HandleFunc("DELETE /v1/admin-roles/{id}", s.deleteAdminRole)
	mux.HandleFunc("GET /v1/role-bindings", s.listRoleBindings)
	mux.HandleFunc("POST /v1/role-bindings", s.createRoleBinding)
	mux.HandleFunc("DELETE /v1/role-bindings/{id}", s.deleteRoleBinding)
	mux.HandleFunc("GET /v1/accounts", s.adminAccounts)
	mux.HandleFunc("POST /v1/accounts", s.adminCreateAccount)
	mux.HandleFunc("GET /v1/account-invitations", s.adminListAccountInvitations)
	mux.HandleFunc("POST /v1/account-invitations", s.adminCreateAccountInvitation)
	mux.HandleFunc("DELETE /v1/account-invitations/{id}", s.adminCancelAccountInvitation)
	mux.HandleFunc("POST /v1/account-invitations/accept", s.acceptAccountInvitation)
	mux.HandleFunc("PATCH /v1/accounts/{username}", s.adminUpdateAccount)
	mux.HandleFunc("DELETE /v1/accounts/{username}", s.adminDeleteAccount)
	mux.HandleFunc("POST /v1/accounts/{username}/ban", s.adminSetAccountBan)
	mux.HandleFunc("DELETE /v1/accounts/{username}/ban", s.adminSetAccountBan)
	mux.HandleFunc("POST /v1/accounts/{username}/permissions", s.adminSetAccountSessionCap)
	mux.HandleFunc("POST /v1/accounts/{username}/password", s.adminResetAccountPassword)
	mux.HandleFunc("POST /v1/accounts/{username}/email", s.adminSetAccountEmail)
	mux.HandleFunc("POST /v1/accounts/{username}/phone", s.adminSetAccountPhone)
	mux.HandleFunc("POST /v1/accounts/{username}/recover", s.adminSendAccountResetEmail)
	mux.HandleFunc("POST /v1/accounts/{username}/sms", s.adminSendAccountSMSCode)
	mux.HandleFunc("POST /v1/accounts/{username}/2fa/reset", s.adminResetAccountTwoFactor)
	mux.HandleFunc("GET /v1/accounts/{username}/login-devices", s.adminListLoginDevices)
	mux.HandleFunc("POST /v1/accounts/{username}/login-devices", s.adminTrustLoginDevice)
	mux.HandleFunc("PUT /v1/accounts/{username}/login-devices/policy", s.adminSetLoginDevicePolicy)
	mux.HandleFunc("DELETE /v1/accounts/{username}/login-devices/{id}", s.adminRevokeLoginDevice)
	mux.HandleFunc("GET /v1/accounts/{username}/sessions", s.adminAccountSessions)
	mux.HandleFunc("POST /v1/accounts/{username}/sessions/revoke-all", s.adminRevokeAccountSessions)
	mux.HandleFunc("DELETE /v1/accounts/{username}/sessions/{id}", s.adminRevokeAccountSession)
	mux.HandleFunc("GET /v1/groups", s.listAccountGroups)
	mux.HandleFunc("POST /v1/groups", s.createAccountGroup)
	mux.HandleFunc("GET /v1/groups/{id}", s.accountGroupDetail)
	mux.HandleFunc("PATCH /v1/groups/{id}", s.updateAccountGroup)
	mux.HandleFunc("DELETE /v1/groups/{id}", s.deleteAccountGroup)
	mux.HandleFunc("GET /v1/groups/{id}/members", s.accountGroupMembers)
	mux.HandleFunc("POST /v1/groups/{id}/members", s.addAccountGroupMember)
	mux.HandleFunc("PATCH /v1/groups/{id}/members/{username}", s.updateAccountGroupMember)
	mux.HandleFunc("DELETE /v1/groups/{id}/members/{username}", s.removeAccountGroupMember)
	mux.HandleFunc("GET /v1/groups/{id}/devices", s.accountGroupDevices)
	mux.HandleFunc("POST /v1/groups/{id}/devices", s.addAccountGroupDevice)
	mux.HandleFunc("DELETE /v1/groups/{id}/devices/{peer}", s.removeAccountGroupDevice)
	mux.HandleFunc("GET /v1/device-policies", s.listDevicePolicies)
	mux.HandleFunc("GET /v1/device-policies/{peer}", s.devicePolicyDetail)
	mux.HandleFunc("PUT /v1/device-policies/{peer}", s.setDevicePolicy)
	mux.HandleFunc("DELETE /v1/device-policies/{peer}", s.deleteDevicePolicy)
	mux.HandleFunc("POST /v1/device-policies/{peer}/receipt", s.reportDevicePolicyReceipt)
	mux.HandleFunc("GET /v1/policies", s.listPolicyObjects)
	mux.HandleFunc("POST /v1/policies", s.createPolicyObject)
	mux.HandleFunc("GET /v1/policies/export", s.exportPolicyObjects)
	mux.HandleFunc("POST /v1/policies/import", s.importPolicyObjects)
	mux.HandleFunc("GET /v1/policies/{id}", s.policyObjectDetail)
	mux.HandleFunc("PUT /v1/policies/{id}", s.updatePolicyObject)
	mux.HandleFunc("DELETE /v1/policies/{id}", s.deletePolicyObject)
	mux.HandleFunc("GET /v1/client-strategies/catalog", s.clientStrategyCatalog)
	mux.HandleFunc("GET /v1/policies/{id}/client-strategy", s.getClientStrategy)
	mux.HandleFunc("PUT /v1/policies/{id}/client-strategy", s.setClientStrategy)
	mux.HandleFunc("GET /v1/device-strategies/{peer}", s.previewClientStrategy)
	mux.HandleFunc("GET /v1/hosts/{peer}/client-strategy", s.fetchHostClientStrategy)
	mux.HandleFunc("POST /v1/hosts/{peer}/client-strategy/receipt", s.reportHostClientStrategyReceipt)
	mux.HandleFunc("POST /v1/account/device-strategies/{peer}/receipt", s.reportViewerClientStrategyReceipt)
	mux.HandleFunc("GET /v1/live-connections", s.listLiveConnections)
	mux.HandleFunc("GET /v1/live-connections/{host}/{connection}", s.getLiveConnection)
	mux.HandleFunc("POST /v1/live-connections/{host}/{connection}/disconnect", s.disconnectLiveConnection)
	mux.HandleFunc("POST /v1/hosts/{peer}/live-connections", s.reportHostLiveConnections)
	mux.HandleFunc("GET /v1/hosts/{peer}/live-connections/{runtime}/commands", s.fetchHostLiveCommands)
	mux.HandleFunc("POST /v1/hosts/{peer}/live-connections/{runtime}/receipts", s.reportHostLiveReceipt)
	mux.HandleFunc("GET /v1/policy-assignments", s.listPolicyAssignments)
	mux.HandleFunc("POST /v1/policy-assignments", s.createPolicyAssignment)
	mux.HandleFunc("POST /v1/policy-assignments/bulk", s.bulkPolicyAssignments)
	mux.HandleFunc("DELETE /v1/policy-assignments/{id}", s.deletePolicyAssignment)
	mux.HandleFunc("POST /v1/access-tickets", s.issueAccessTicket)
	mux.HandleFunc("POST /v1/emergency-access", s.issueEmergencyAccess)
	mux.HandleFunc("GET /metrics", s.metrics)
	return s.instrument(mux)
}

type registerRequest struct {
	ID          string `json:"id"`
	PublicKey   string `json:"public_key"`
	Fingerprint string `json:"fingerprint"`
	Hostname    string `json:"hostname"`
	Platform    string `json:"platform"`
	Version     string `json:"version"`
	Timestamp   int64  `json:"timestamp"`
	Signature   string `json:"signature"`
	// MetadataSignature binds hostname, platform and version to the same host
	// key as Signature. It is optional so older agents keep registering, but
	// RequireHostMetadata rejects registrations that leave it out.
	MetadataSignature string `json:"metadata_signature,omitempty"`
	// OldID asks the server to move a durable identity to ID. It must be
	// accompanied by MigrateSignature, made with the same host key over both
	// ids, which proves the caller owns the old record.
	OldID            string `json:"old_id,omitempty"`
	MigrateSignature string `json:"migrate_signature,omitempty"`
	// WakeRelay marks an agent that is willing to broadcast magic packets for
	// other hosts. WakeTargets is the directed broadcast list the agent can
	// reach; the server only hands a wake job to relay agents that share an
	// endpoint with the target's own last report.
	WakeRelay   bool     `json:"wake_relay,omitempty"`
	WakeTargets []string `json:"wake_targets,omitempty"`
}

type registerResponse struct {
	ID              string   `json:"id"`
	Relay           string   `json:"relay"`
	Relays          []string `json:"relays,omitempty"`
	Punch           string   `json:"punch"`
	PunchV6         string   `json:"punch_v6,omitempty"`
	TCPPunch        string   `json:"tcp_punch,omitempty"`
	ExpiresInSec    int64    `json:"expires_in_sec"`
	PublicKey       string   `json:"public_key,omitempty"`
	ServerPublicKey string   `json:"server_public_key,omitempty"`
	Binding         string   `json:"binding,omitempty"`
	Carrier         string   `json:"carrier,omitempty"`
	CarrierV6       string   `json:"carrier_v6,omitempty"`
	CarrierToken    string   `json:"carrier_token,omitempty"`
	// MigratedFrom echoes old_id after a successful registration so the host
	// can clear its pending migration state. It is informational: an unknown
	// old id also yields it, which makes a retry idempotent.
	MigratedFrom string        `json:"migrated_from,omitempty"`
	Software     *softwareInfo `json:"software,omitempty"`
	// ConfigSerial and RendezvousServers carry the operator's alternative
	// rendezvous endpoints. A client keeps the list at the highest serial it
	// has seen and falls back to the next entry when its current server stops
	// answering.
	ConfigSerial      int64    `json:"config_serial,omitempty"`
	RendezvousServers []string `json:"rendezvous_servers,omitempty"`
	// Wake carries cross-subnet Wake-on-LAN jobs for this agent to broadcast on
	// its own link. Agents without the relay enabled never receive one.
	Wake []wake.Job `json:"wake,omitempty"`
	// DevicePolicy tells a managed host which policy version to enforce. It is
	// absent for unmanaged hosts, which keep the local-authentication behavior.
	// The account allow list is applied at ticket issuance and deliberately not
	// sent: a host only enforces "managed" and the signed ticket.
	DevicePolicy *hostDevicePolicy `json:"device_policy,omitempty"`
	// ControlPolicy is a complete independently signed CRP1 snapshot, including
	// known unbound/deleted subjects. It is not a host application receipt.
	ControlPolicy        string `json:"control_policy,omitempty"`
	ControlEventsVersion uint32 `json:"control_events_version,omitempty"`
}

// hostDevicePolicy is the server's policy statement for one managed host.
type hostDevicePolicy struct {
	Mode              string `json:"mode"`
	PermissionCeiling uint32 `json:"permission_ceiling,omitempty"`
	PolicyVersion     uint32 `json:"policy_version"`
	UpdatedAtMS       int64  `json:"updated_at_ms"`
}

// softwareInfo mirrors RustDesk's SoftwareUpdate reply: the newest version and
// where to download it. Clients compare it with their own build.
type softwareInfo struct {
	Version string `json:"version"`
	URL     string `json:"url"`
	// SHA256, Size and Signature are present when the server hosts the file
	// itself. Signature is Ed25519 over version, url, sha256 and size with the
	// server identity, so a client that pinned the server key can reject a
	// swapped notice or binary.
	SHA256    string `json:"sha256,omitempty"`
	Size      int64  `json:"size,omitempty"`
	Signature string `json:"signature,omitempty"`
	// PublisherKeyID and PublisherSignature are a second, independent
	// signature made with the release publisher key. A client that pins that
	// key still rejects a build signed only by the rendezvous server.
	PublisherKeyID     string `json:"publisher_key_id,omitempty"`
	PublisherSignature string `json:"publisher_sig,omitempty"`
}

type lookupResponse struct {
	ID              string   `json:"id"`
	Online          bool     `json:"online"`
	Candidate       string   `json:"candidate,omitempty"`
	CandidateV6     string   `json:"candidate_v6,omitempty"`
	Candidates      []string `json:"candidates,omitempty"`
	Relay           string   `json:"relay,omitempty"`
	Relays          []string `json:"relays,omitempty"`
	Punch           string   `json:"punch"`
	PunchV6         string   `json:"punch_v6,omitempty"`
	TCPPunch        string   `json:"tcp_punch,omitempty"`
	Fingerprint     string   `json:"fingerprint,omitempty"`
	PublicKey       string   `json:"public_key,omitempty"`
	ServerPublicKey string   `json:"server_public_key,omitempty"`
	Binding         string   `json:"binding,omitempty"`
	LocalAddrs      []string `json:"local_addrs,omitempty"`
	LocalAddrsV6    []string `json:"local_addrs_v6,omitempty"`
	NATType         string   `json:"nat_type,omitempty"`
	// UpnpPort is the host's self-reported gateway mapping. Viewers combine it
	// with the observed candidate IP to probe a stable external port.
	UpnpPort int    `json:"upnp_port,omitempty"`
	Hostname string `json:"hostname,omitempty"`
	Platform string `json:"platform,omitempty"`
	Version  string `json:"version,omitempty"`
	// MetadataSignature lets a client holding PublicKey verify those values.
	MetadataSignature string   `json:"metadata_signature,omitempty"`
	Alias             string   `json:"alias,omitempty"`
	Tags              []string `json:"tags,omitempty"`
	LastSeenMS        int64    `json:"last_seen_ms,omitempty"`
	ExpiresInMS       int64    `json:"expires_in_ms"`
	Carrier           string   `json:"carrier,omitempty"`
	CarrierV6         string   `json:"carrier_v6,omitempty"`
	CarrierToken      string   `json:"carrier_token,omitempty"`
	RelayOnly         bool     `json:"relay_only,omitempty"`
	// Transport is the path the server believes is usable: direct when a
	// candidate was reported, carrier when only the shared carrier link proves
	// the host alive, relay otherwise. It is a hint; viewers may still try
	// every candidate.
	Transport string        `json:"transport,omitempty"`
	Software  *softwareInfo `json:"software,omitempty"`
	// ConfigSerial and RendezvousServers mirror the registration reply so a
	// viewer that only performs lookups still learns about failover servers.
	// AccessTicket is present only when the lookup carried the connection's
	// ephemeral client_public_key, the caller authenticated as an account and
	// the device is managed. The viewer presents it, with the matching proof,
	// on the connection it opens; unmanaged devices need no ticket.
	AccessTicket *lookupAccessTicket `json:"access_ticket,omitempty"`
	// Transport tickets are minted when the lookup carries the agent's
	// ephemeral transport_public_key. They are separate from the access ticket:
	// one credential per transport purpose, bound to the host, the requesting
	// subject and the agent key, and never usable for application admission.
	TransportPunch   *lookupTransportTicket `json:"transport_punch,omitempty"`
	TransportRelay   *lookupTransportTicket `json:"transport_relay,omitempty"`
	TransportCarrier *lookupTransportTicket `json:"transport_carrier,omitempty"`
	// ViewerStrategy is an authenticated per-account delivery of settings for
	// this target device. It independently describes the Viewer consumer; a
	// host receipt can never satisfy it.
	ViewerStrategy    *account.ViewerStrategyDelivery `json:"viewer_strategy,omitempty"`
	ConfigSerial      int64                           `json:"config_serial,omitempty"`
	RendezvousServers []string                        `json:"rendezvous_servers,omitempty"`
}

type batchLookupResponse struct {
	Hosts   []lookupResponse `json:"hosts"`
	Missing []string         `json:"missing,omitempty"`
	// Denied lists ids whose device policy refused this caller. They are
	// separate from missing so a client can distinguish "gone" from "no access".
	Denied            []string      `json:"denied,omitempty"`
	Software          *softwareInfo `json:"software,omitempty"`
	ConfigSerial      int64         `json:"config_serial,omitempty"`
	RendezvousServers []string      `json:"rendezvous_servers,omitempty"`
}

func (s *server) register(w http.ResponseWriter, r *http.Request) {
	if !s.hostAuthorized(r) {
		writeError(w, http.StatusUnauthorized, "server key was not accepted")
		return
	}
	var req registerRequest
	if err := decodeBody(w, r, &req); err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	if !registry.ValidID(req.ID) {
		writeError(w, http.StatusBadRequest, "id must be 1..64 characters of [A-Za-z0-9_.-]")
		return
	}
	clientAddr := s.clientIP(r)
	if s.cfg.Blocker != nil {
		if ok, reason := s.cfg.Blocker.Allow(clientAddr, req.ID); !ok {
			s.cfg.Logger.Warn("registration blocked", "id", req.ID, "ip", clientAddr, "reason", reason)
			w.Header().Set("Retry-After", "1")
			writeError(w, http.StatusTooManyRequests, "too many registration attempts; retry later")
			return
		}
	}
	pub, err := identity.ParsePublicKey(req.PublicKey)
	if err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	now := time.Now()
	signedAt := time.Unix(req.Timestamp, 0)
	if req.Timestamp == 0 || now.Sub(signedAt) > maxSkew || signedAt.Sub(now) > maxSkew {
		writeError(w, http.StatusUnauthorized, "registration timestamp is outside the allowed window")
		return
	}
	msg := identity.RegisterMessage(req.ID, req.Fingerprint, req.Timestamp)
	if !identity.Verify(pub, msg, req.Signature) {
		writeError(w, http.StatusUnauthorized, "registration signature was not accepted")
		return
	}
	if req.MetadataSignature == "" {
		if s.cfg.RequireHostMetadata {
			writeError(w, http.StatusUnauthorized, "registration must include a signed metadata report")
			return
		}
	} else if !identity.Verify(pub, identity.HostMetadataMessage(req.ID, req.Hostname, req.Platform, req.Version), req.MetadataSignature) {
		writeError(w, http.StatusUnauthorized, "registration metadata signature was not accepted")
		return
	}
	if req.OldID != "" {
		if !registry.ValidID(req.OldID) {
			writeError(w, http.StatusBadRequest, "old_id must be 1..64 characters of [A-Za-z0-9_.-]")
			return
		}
		if req.OldID == req.ID {
			writeError(w, http.StatusBadRequest, "old_id must differ from id")
			return
		}
		if !identity.Verify(pub, identity.MigrateMessage(req.OldID, req.ID, req.Timestamp), req.MigrateSignature) {
			writeError(w, http.StatusUnauthorized, "id migration signature was not accepted")
			return
		}
	} else if req.MigrateSignature != "" {
		writeError(w, http.StatusBadRequest, "migrate_signature requires old_id")
		return
	}

	if s.cfg.RegisterThrottle != nil {
		if ok, retry := s.cfg.RegisterThrottle.Allow(req.ID); !ok {
			seconds := int((retry + time.Second - 1) / time.Second)
			if seconds < 1 {
				seconds = 1
			}
			s.cfg.Logger.Warn("registration throttled", "id", req.ID, "ip", clientAddr)
			w.Header().Set("Retry-After", strconv.Itoa(seconds))
			writeError(w, http.StatusTooManyRequests, "too frequent registration attempts for this id; retry later")
			return
		}
	}

	// Remember the old lease before Register drops it so its relay slot can be
	// released exactly the way an explicit unregister would.
	previous, hadPrevious := registry.Host{}, false
	if req.OldID != "" {
		previous, hadPrevious = s.cfg.Registry.Lookup(req.OldID)
	}

	// WakeTargets is nil when the field was absent, which keeps the previous
	// report across a renewal; a present list is normalized and may be empty,
	// clearing links the agent no longer has.
	var wakeTargets []string
	if req.WakeTargets != nil {
		wakeTargets = wol.NormalizeTargets(req.WakeTargets)
	}

	host, err := s.cfg.Registry.Register(registry.RegisterRequest{
		ID:                req.ID,
		PublicKey:         req.PublicKey,
		Fingerprint:       req.Fingerprint,
		Hostname:          req.Hostname,
		Platform:          req.Platform,
		Version:           req.Version,
		MetadataSignature: req.MetadataSignature,
		TTL:               s.cfg.TTL,
		OldID:             req.OldID,
		WakeTargets:       wakeTargets,
	})
	if err != nil {
		if errors.Is(err, registry.ErrKeyMismatch) {
			writeError(w, http.StatusForbidden, "host id is already registered with another public key")
			return
		}
		if errors.Is(err, registry.ErrMigrationDenied) {
			writeError(w, http.StatusForbidden, "old id belongs to another public key")
			return
		}
		if errors.Is(err, registry.ErrIdentityDisabled) {
			writeError(w, http.StatusForbidden, "host identity is disabled by an administrator")
			return
		}
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	if hadPrevious {
		s.releaseLease(req.OldID, previous)
	}
	if req.OldID != "" {
		s.cfg.Logger.Info("host id migrated", "from", req.OldID, "to", req.ID, "ip", clientAddr)
	}
	if s.cfg.IPChanges != nil {
		s.cfg.IPChanges.Observe(req.ID, clientAddr)
	}
	// Resolve the current policy before leasing a relay slot: a standalone
	// node learns the managed flag from the lease, so a stale registry value
	// would let the legacy carrier token survive one renewal.
	policies, err := s.hostPolicies(req.ID)
	if err != nil {
		// Returning no policy would make a managed host treat itself as
		// unmanaged, so an unreadable base policy refuses the renewal instead.
		s.cfg.Logger.Error("read device policy for registration", "id", req.ID, "error", err)
		writeError(w, http.StatusServiceUnavailable, "device policy is unavailable")
		return
	}
	if policies.controlErr != nil {
		// The registration still carries the exact base policy. A missing role
		// snapshot cannot widen access: the agent keeps its last verified one
		// and a host without one refuses role-scoped tickets.
		s.reportControlPolicyUnavailable(r, req.ID, policies.controlErr)
	}
	policy, controlPolicy := policies.device, policies.control
	if policy == nil {
		s.cfg.Registry.SetPolicy(req.ID, false, 0)
		host.Managed, host.PolicyVersion = false, 0
	} else {
		s.cfg.Registry.SetPolicy(req.ID, true, policy.PolicyVersion)
		host.Managed, host.PolicyVersion = true, policy.PolicyVersion
	}
	relayEndpoint, relays, carrier, carrierV6, err := s.assignRelay(req.ID, req.PublicKey, host, s.clientLocation(clientAddr))
	if err != nil {
		// Every registered host competes for one relay port, while hbbs relays
		// any number of peers through one listener. Refusing the registration
		// would take a host offline even when a direct punch still works, so an
		// exhausted local pool degrades to direct-only. Relay-only mode has no
		// direct path to fall back to and keeps refusing.
		if !errors.Is(err, relay.ErrNoFreePort) || s.relayOnly() {
			writeError(w, http.StatusServiceUnavailable, "no relay port is available")
			return
		}
		s.mu.Lock()
		s.relayLeaseMissing++
		s.mu.Unlock()
		// A lease that moved from a relay node cannot survive the fallback. Clear
		// it so a lookup stops advertising an endpoint that was just released.
		s.cfg.Registry.SetRelay(req.ID, 0, "")
		s.cfg.Logger.Warn("relay ports exhausted; host registers without a relay lease",
			"id", req.ID, "ip", clientAddr, "direct_only", true)
		relayEndpoint, relays, carrier, carrierV6 = "", nil, "", ""
	}
	// The register reply addresses the host itself. A host on the server's LAN
	// is given the local relay address so it never has to hairpin through the
	// public one; every other host keeps the advertised endpoint.
	if lease, ok := s.cfg.Registry.Lookup(req.ID); ok && s.cfg.LANMask.Contains(net.ParseIP(clientAddr)) {
		relayEndpoint, relays, carrier = s.localRelayForHost(lease, relayEndpoint, relays, carrier)
	}
	resp := registerResponse{
		ID:                   req.ID,
		Relay:                relayEndpoint,
		Relays:               relays,
		Punch:                s.cfg.PunchAddr,
		PunchV6:              s.punchV6(r),
		TCPPunch:             s.cfg.TCPPunchAddr,
		ExpiresInSec:         int64(s.cfg.TTL / time.Second),
		PublicKey:            host.PublicKey,
		ServerPublicKey:      s.cfg.Identity.PublicKeyText(),
		Carrier:              carrier,
		CarrierV6:            carrierV6,
		CarrierToken:         host.CarrierToken,
		DevicePolicy:         policy,
		ControlPolicy:        controlPolicy,
		ControlEventsVersion: 2,
		MigratedFrom:         req.OldID,
		Software:             s.software(),
	}
	resp.ConfigSerial, resp.RendezvousServers = s.rendezvousConfig()
	// Match jobs against the persisted report so a relay agent that omits the
	// field on a renewal still uses the link it registered earlier.
	effectiveTargets := wakeTargets
	if record, ok := s.cfg.Registry.Identity(req.ID); ok {
		effectiveTargets = record.WakeTargets
	}
	resp.Wake = s.wake.PendingFor(req.ID, req.WakeRelay, effectiveTargets)
	if binding, err := s.binding(host, now); err == nil {
		resp.Binding = binding
	} else {
		s.cfg.Logger.Error("sign host binding", "id", host.ID, "error", err)
	}
	writeJSON(w, http.StatusOK, resp)
}

// punchV6 returns the IPv6 rendezvous endpoint a host should keep alive
// towards. An explicit PunchAddrV6 wins; otherwise the address the client
// dialed is used, which is right for a directly reachable server. A non-IPv6
// local address (or a host-header port that cannot be split) yields no v6
// endpoint, preserving IPv4-only behaviour.
func (s *server) punchV6(r *http.Request) string {
	if s.cfg.PunchAddrV6 != "" {
		return s.cfg.PunchAddrV6
	}
	if s.cfg.PunchAddr == "" {
		return ""
	}
	_, port, err := net.SplitHostPort(s.cfg.PunchAddr)
	if err != nil {
		return ""
	}
	local, ok := r.Context().Value(http.LocalAddrContextKey).(net.Addr)
	if !ok {
		return ""
	}
	host, _, err := net.SplitHostPort(local.String())
	if err != nil {
		return ""
	}
	ip := net.ParseIP(strings.Trim(host, "[]"))
	if ip == nil || ip.To4() != nil || ip.IsUnspecified() {
		return ""
	}
	return net.JoinHostPort(ip.String(), port)
}

func (s *server) lookup(w http.ResponseWriter, r *http.Request) {
	subject, ok := s.resolveLookupSubject(r)
	if !ok {
		writeError(w, http.StatusUnauthorized, "server key was not accepted")
		return
	}
	id := r.PathValue("id")
	if !registry.ValidID(id) {
		writeError(w, http.StatusNotFound, "host is not registered")
		return
	}
	resp, ok := s.hostLookup(id, time.Now(), s.relayOnly(), net.ParseIP(s.clientIP(r)))
	if !ok {
		writeError(w, http.StatusNotFound, "host is not registered")
		return
	}
	if allowed, reason, err := s.lookupAdmission(id, subject); err != nil {
		s.cfg.Logger.Error("lookup device policy", "id", id, "error", err)
		writeError(w, http.StatusInternalServerError, "could not check the device policy")
		return
	} else if !allowed {
		writeError(w, http.StatusForbidden, reason)
		return
	}
	if !s.attachLookupTicket(w, r, subject, id, resp.Fingerprint, &resp) {
		return
	}
	if !s.attachLookupTransport(w, r, subject, id, &resp) {
		return
	}
	s.attachLookupViewerStrategy(r, subject, id, &resp)
	resp.Software = s.software()
	resp.PunchV6 = s.punchV6(r)
	resp.ConfigSerial, resp.RendezvousServers = s.rendezvousConfig()
	writeJSON(w, http.StatusOK, resp)
}

// lookupBatch answers address-book refreshes with one round trip. Unknown IDs
// are reported separately instead of failing the request, so a viewer can
// render the peers it does know about while flagging stale entries.
func (s *server) lookupBatch(w http.ResponseWriter, r *http.Request) {
	subject, ok := s.resolveLookupSubject(r)
	if !ok {
		writeError(w, http.StatusUnauthorized, "server key was not accepted")
		return
	}
	ids, err := parseIDs(r.URL.Query().Get("ids"))
	if err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	now := time.Now()
	relayOnly := s.relayOnly()
	viewerIP := net.ParseIP(s.clientIP(r))
	resp := batchLookupResponse{
		Hosts:    make([]lookupResponse, 0, len(ids)),
		Software: s.software(),
	}
	resp.ConfigSerial, resp.RendezvousServers = s.rendezvousConfig()
	for _, id := range ids {
		host, ok := s.hostLookup(id, now, relayOnly, viewerIP)
		if !ok {
			resp.Missing = append(resp.Missing, id)
			continue
		}
		allowed, _, err := s.lookupAdmission(id, subject)
		if err != nil {
			s.cfg.Logger.Error("batch lookup device policy", "id", id, "error", err)
			writeError(w, http.StatusInternalServerError, "could not check the device policy")
			return
		}
		if !allowed {
			resp.Denied = append(resp.Denied, id)
			continue
		}
		host.PunchV6 = s.punchV6(r)
		resp.Hosts = append(resp.Hosts, host)
	}
	writeJSON(w, http.StatusOK, resp)
}

const maxBatchIDs = 200

func parseIDs(raw string) ([]string, error) {
	parts := strings.Split(raw, ",")
	ids := make([]string, 0, len(parts))
	seen := make(map[string]struct{}, len(parts))
	for _, part := range parts {
		id := strings.TrimSpace(part)
		if id == "" {
			return nil, errors.New("ids must be a comma-separated list of host ids")
		}
		if !registry.ValidID(id) {
			return nil, fmt.Errorf("id %q must be 1..64 characters of [A-Za-z0-9_.-]", id)
		}
		if _, dup := seen[id]; dup {
			continue
		}
		seen[id] = struct{}{}
		ids = append(ids, id)
		if len(ids) > maxBatchIDs {
			return nil, fmt.Errorf("at most %d ids per request", maxBatchIDs)
		}
	}
	return ids, nil
}

// hostLookup builds the response shared by the single and batch endpoints.
// viewerIP is the address that asked, which together with the host's observed
// address decides the LAN/WAN forced-relay rule.
func (s *server) hostLookup(id string, now time.Time, relayOnly bool, viewerIP net.IP) (lookupResponse, bool) {
	host, live := s.cfg.Registry.Lookup(id)
	if !live {
		record, ok := s.cfg.Registry.Identity(id)
		if !ok {
			return lookupResponse{}, false
		}
		// An expired lease keeps the ID -> key binding. Peers can still learn
		// the identity (and verify it later) but cannot connect until the host
		// comes back, matching RustDesk's persistent peer records.
		host = registry.Host{ID: record.ID, PublicKey: record.PublicKey, Fingerprint: record.Fingerprint}
	}
	carrierLinked := false
	switch {
	case host.RelayNode != "":
		carrierLinked = s.cfg.RelayPool != nil && s.cfg.RelayPool.HostLinked(host.RelayNode, id)
	case s.cfg.Relay != nil:
		carrierLinked = s.cfg.Relay.HostLinked(id)
	}
	udpLive := live && s.cfg.Registry.Online(host)
	online := udpLive
	if live && carrierLinked {
		// The shared carrier proves the host is up even when UDP keepalives
		// cannot leave its network, matching hbbs's TCP/WS rendezvous fallback.
		online = true
	}
	if live && s.cfg.HostControlLinked != nil && s.cfg.HostControlLinked(id) {
		online = true
	}
	resp := lookupResponse{
		ID:              host.ID,
		Online:          online,
		Punch:           s.cfg.PunchAddr,
		Fingerprint:     host.Fingerprint,
		PublicKey:       host.PublicKey,
		ServerPublicKey: s.cfg.Identity.PublicKeyText(),
		RelayOnly:       relayOnly,
	}
	record, hasRecord := s.cfg.Registry.Identity(host.ID)
	if hasRecord {
		resp.Hostname = record.Hostname
		resp.Platform = record.Platform
		resp.Version = record.Version
		resp.MetadataSignature = record.MetadataSignature
		resp.Alias = record.Alias
		resp.Tags = record.Tags
	}
	if !relayOnly {
		resp.LocalAddrs = host.LocalAddrs
		resp.LocalAddrsV6 = host.LocalAddrsV6
		resp.NATType = host.NATType
		resp.UpnpPort = host.UpnpPort
		// TCP punching is a direct path too, and the listener refuses while
		// relay-only, so a viewer is never told about an endpoint that would
		// turn it down.
		resp.TCPPunch = s.cfg.TCPPunchAddr
	}
	if binding, err := s.binding(host, now); err == nil {
		resp.Binding = binding
	}
	viewerLAN := s.cfg.LANMask.Contains(viewerIP)
	if resp.Online {
		switch {
		case relayOnly:
			// RustDesk forces clients to relay by reporting a symmetric NAT
			// alongside an empty candidate list.
			resp.NATType = "symmetric"
		case !udpLive:
			// Only the carrier link proves liveness, so the last UDP mapping
			// is too old to punch at; hide it and let transport name the
			// carrier. Local addresses go with the mapping.
			resp.LocalAddrs = nil
			resp.LocalAddrsV6 = nil
		default:
			resp.Candidate = host.Candidate
			resp.CandidateV6 = host.CandidateV6
			resp.Candidates = append(resp.Candidates, host.Candidate, host.CandidateV6)
			resp.Candidates = append(resp.Candidates, host.LocalAddrs...)
			resp.Candidates = append(resp.Candidates, host.LocalAddrsV6...)
			resp.Candidates = dedupe(resp.Candidates)
		}
		// hbbs's peer_is_lan ^ is_lan: a LAN host and a WAN viewer cannot open
		// a hole to each other, so both sides are told the peer is symmetric
		// and start on the relay.
		if s.lanXOR(host, viewerIP) {
			resp.NATType = "symmetric"
		}
		resp.CarrierToken = host.CarrierToken
		resp.Carrier = s.carrierEndpointFor(host, viewerLAN)
		resp.CarrierV6 = s.carrierEndpointV6(host)
		resp.Transport = s.transport(host, carrierLinked, len(resp.Candidates) > 0)
	}
	if host.RelayPort != 0 {
		resp.Relay = net.JoinHostPort(s.relayHostForViewer(host, viewerLAN), strconv.Itoa(host.RelayPort))
		resp.Relays = s.relayEndpoints(host, host.RelayPort, viewerLAN)
	}
	if !host.LastSeen.IsZero() {
		resp.LastSeenMS = now.Sub(host.LastSeen).Milliseconds()
	} else if hasRecord && !record.LastSeen.IsZero() {
		// An offline peer still reports when it was last registered, matching
		// hbbs's last_online for peers without a live lease.
		resp.LastSeenMS = now.Sub(record.LastSeen).Milliseconds()
	}
	if live {
		resp.ExpiresInMS = host.ExpiresAt.Sub(now).Milliseconds()
	}
	return resp, true
}

func (s *server) unregister(w http.ResponseWriter, r *http.Request) {
	id := r.PathValue("id")
	principal, ok := s.devicePermissionActor(w, r, account.PermissionDevicesDelete, id)
	if !ok {
		return
	}
	actor := principal.Actor
	host, ok := s.cfg.Registry.Remove(id)
	if !ok {
		writeError(w, http.StatusNotFound, "host is not registered")
		return
	}
	s.releaseLease(id, host)
	s.recordAudit(r, actor, account.AuditDeviceLeaseRemove, "removed lease for "+id, true)
	w.WriteHeader(http.StatusNoContent)
}

// releaseLease frees the relay slot a live lease owned. Shared with identity
// migration, which removes the old lease without an explicit unregister.
func (s *server) releaseLease(id string, host registry.Host) {
	if host.RelayNode != "" {
		if s.cfg.RelayPool != nil {
			s.cfg.RelayPool.ReleaseAsync(host.RelayNode, id)
		}
		return
	}
	s.cfg.Relay.Release(id)
}

// resetIdentity is the administrative escape hatch for a lost host key. It
// removes the permanent binding as well as any live lease.
func (s *server) resetIdentity(w http.ResponseWriter, r *http.Request) {
	id := r.PathValue("id")
	principal, ok := s.devicePermissionActor(w, r, account.PermissionDevicesDelete, id)
	if !ok {
		return
	}
	actor := principal.Actor
	host, _ := s.cfg.Registry.Lookup(id)
	removed, err := s.cfg.Registry.RemoveIdentity(id)
	if err != nil {
		writeError(w, http.StatusInternalServerError, "could not persist the identity removal")
		return
	}
	if !removed {
		writeError(w, http.StatusNotFound, "host identity is unknown")
		return
	}
	s.releaseLease(id, host)
	s.recordAudit(r, actor, account.AuditDeviceReset, "reset identity "+id, true)
	w.WriteHeader(http.StatusNoContent)
}

type identityLabelsRequest struct {
	Alias    *string   `json:"alias"`
	Tags     *[]string `json:"tags"`
	Disabled *bool     `json:"disabled"`
	Owner    *string   `json:"owner"`
}

type identityLabelsResponse struct {
	ID       string   `json:"id"`
	Alias    string   `json:"alias,omitempty"`
	Tags     []string `json:"tags,omitempty"`
	Disabled bool     `json:"disabled"`
	Owner    string   `json:"owner,omitempty"`
}

// updateIdentity sets operator-managed device state: display labels, the
// disabled block and the owner account name. Unlike host-reported metadata,
// these survive host renewals and are never accepted from a registration body.
func (s *server) updateIdentity(w http.ResponseWriter, r *http.Request) {
	id := r.PathValue("id")
	principal, ok := s.deviceActor(w, r, consoleWrite, id)
	if !ok {
		return
	}
	actor := principal.Actor
	if !registry.ValidID(id) {
		writeError(w, http.StatusNotFound, "host identity is unknown")
		return
	}
	var req identityLabelsRequest
	if err := decodeBody(w, r, &req); err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	if req.Alias == nil && req.Tags == nil && req.Disabled == nil && req.Owner == nil {
		writeError(w, http.StatusBadRequest, "alias, tags, disabled or owner is required")
		return
	}
	record, found := s.cfg.Registry.Identity(id)
	if !found {
		writeError(w, http.StatusNotFound, "host identity is unknown")
		return
	}
	if req.Alias != nil || req.Tags != nil {
		updated, ok, err := s.cfg.Registry.SetLabels(id, req.Alias, req.Tags)
		if err != nil {
			writeError(w, http.StatusInternalServerError, "could not persist identity labels")
			return
		}
		if !ok {
			writeError(w, http.StatusNotFound, "host identity is unknown")
			return
		}
		record = updated
		s.recordAudit(r, actor, account.AuditDeviceLabels,
			"labels for "+id+" alias="+record.Alias, true)
	}
	if req.Owner != nil {
		owner := strings.TrimSpace(*req.Owner)
		if owner != "" {
			if s.cfg.Accounts == nil {
				writeError(w, http.StatusBadRequest, "accounts are not enabled")
				return
			}
			if _, err := s.cfg.Accounts.FindUser(owner); err != nil {
				if errors.Is(err, account.ErrUnknownUser) {
					writeError(w, http.StatusBadRequest, "owner must be an existing account")
					return
				}
				s.cfg.Logger.Error("device owner lookup", "id", id, "owner", owner, "error", err)
				writeError(w, http.StatusInternalServerError, "could not read the owner account")
				return
			}
		}
		updated, ok, err := s.cfg.Registry.SetOwner(id, owner)
		if err != nil {
			writeError(w, http.StatusInternalServerError, "could not persist the device owner")
			return
		}
		if !ok {
			writeError(w, http.StatusNotFound, "host identity is unknown")
			return
		}
		record = updated
		s.recordAudit(r, actor, account.AuditDeviceOwner,
			"owner for "+id+" set to "+record.Owner, true)
	}
	if req.Disabled != nil {
		previous, found, err := s.setDeviceDisabled(r, actor, id, *req.Disabled)
		if err != nil {
			writeError(w, http.StatusInternalServerError, "could not persist the device state")
			return
		}
		if !found {
			writeError(w, http.StatusNotFound, "host identity is unknown")
			return
		}
		record = previous
	}
	writeJSON(w, http.StatusOK, identityLabelsResponse{
		ID: record.ID, Alias: record.Alias, Tags: record.Tags,
		Disabled: record.Disabled, Owner: record.Owner,
	})
}

// setDeviceDisabled applies the administrative disable flag and its side
// effects: the live lease is released when the device is disabled and every
// change is audited. Both the single-device PATCH and the bulk endpoint use it.
func (s *server) setDeviceDisabled(r *http.Request, actor, id string, disabled bool) (registry.Identity, bool, error) {
	previous, dropped, hadLease, err := s.cfg.Registry.SetDisabled(id, disabled)
	if err != nil {
		return registry.Identity{}, false, err
	}
	if !hadLease && previous.ID == "" {
		return registry.Identity{}, false, nil
	}
	if disabled {
		if hadLease {
			s.releaseLease(id, dropped)
		}
		s.recordAudit(r, actor, account.AuditDeviceDisable, "disabled "+id, true)
		s.cfg.Logger.Info("device disabled", "id", id, "actor", actor)
	} else {
		s.recordAudit(r, actor, account.AuditDeviceEnable, "enabled "+id, true)
		s.cfg.Logger.Info("device enabled", "id", id, "actor", actor)
	}
	return previous, true, nil
}

type deviceBulkRequest struct {
	IDs      []string `json:"ids"`
	Disabled *bool    `json:"disabled"`
}

type deviceBulkResponse struct {
	Disabled bool     `json:"disabled"`
	Updated  []string `json:"updated"`
	Missing  []string `json:"missing"`
}

// bulkDevices disables or enables several devices in one call. Unknown ids are
// reported back instead of failing the whole request, so a console selection
// that went stale still applies to the devices that remain.
func (s *server) bulkDevices(w http.ResponseWriter, r *http.Request) {
	scope, ok := s.deviceCollectionActor(w, r, account.PermissionDevicesWrite)
	if !ok {
		return
	}
	var req deviceBulkRequest
	if err := decodeBody(w, r, &req); err != nil {
		writeError(w, http.StatusBadRequest, err.Error())
		return
	}
	if req.Disabled == nil {
		writeError(w, http.StatusBadRequest, "disabled is required")
		return
	}
	if len(req.IDs) == 0 {
		writeError(w, http.StatusBadRequest, "ids are required")
		return
	}
	if len(req.IDs) > maxBatchIDs {
		writeError(w, http.StatusBadRequest, "at most "+strconv.Itoa(maxBatchIDs)+" ids are allowed")
		return
	}
	ids := make([]string, 0, len(req.IDs))
	seen := make(map[string]bool, len(req.IDs))
	for _, id := range req.IDs {
		id = strings.TrimSpace(id)
		if !registry.ValidID(id) {
			writeError(w, http.StatusBadRequest, "ids must be host ids")
			return
		}
		if seen[id] {
			continue
		}
		seen[id] = true
		ids = append(ids, id)
	}
	if scope.allowed != nil {
		for _, id := range ids {
			if !scope.allowed[id] {
				writeError(w, http.StatusForbidden, "device is outside the authorized scope")
				return
			}
		}
	}
	resp := deviceBulkResponse{Disabled: *req.Disabled, Updated: []string{}, Missing: []string{}}
	for _, id := range ids {
		if _, found, err := s.setDeviceDisabled(r, scope.principal.Actor, id, *req.Disabled); err != nil {
			s.cfg.Logger.Error("bulk device state", "id", id, "error", err)
			writeError(w, http.StatusInternalServerError, "could not persist the device state")
			return
		} else if !found {
			resp.Missing = append(resp.Missing, id)
			continue
		}
		resp.Updated = append(resp.Updated, id)
	}
	if *req.Disabled {
		s.cfg.Logger.Info("devices disabled", "count", len(resp.Updated), "actor", scope.principal.Actor)
	} else {
		s.cfg.Logger.Info("devices enabled", "count", len(resp.Updated), "actor", scope.principal.Actor)
	}
	writeJSON(w, http.StatusOK, resp)
}

func (s *server) serverInfo(w http.ResponseWriter, _ *http.Request) {
	carrier := ""
	if port := s.cfg.Relay.CarrierPort(); port != 0 {
		carrier = net.JoinHostPort(s.cfg.RelayHost, strconv.Itoa(port))
	}
	info := map[string]any{
		"version":               apiVer,
		"public_key":            s.cfg.Identity.PublicKeyText(),
		"punch":                 s.cfg.PunchAddr,
		"punch_v6":              s.cfg.PunchAddrV6,
		"tcp_punch":             s.cfg.TCPPunchAddr,
		"carrier":               carrier,
		"carrier_v6":            s.localCarrierV6(),
		"tls":                   s.cfg.TLS,
		"host_ttl_sec":          int64(s.cfg.TTL / time.Second),
		"relay_configured":      s.cfg.RelayHost != "",
		"relay_servers":         s.relayServers(),
		"relay_only":            s.relayOnly(),
		"punch_udp_read_buffer": s.cfg.PunchReadBuffer,
		"relay_udp_read_buffer": s.cfg.Relay.ReadBuffer(),
		"accounts":              s.cfg.Accounts != nil,
	}
	if s.cfg.RelayPool != nil {
		info["relay_nodes"] = s.cfg.RelayPool.Status()
	}
	if software := s.software(); software != nil {
		info["software"] = software
	}
	if serial, servers := s.rendezvousConfig(); len(servers) > 0 {
		info["config_serial"] = serial
		info["rendezvous_servers"] = servers
	}
	writeJSON(w, http.StatusOK, info)
}

// software returns the advertised update, or nil when the operator did not
// configure one. RustDesk sends SoftwareUpdate only when its URL-derived
// version is non-empty, so an unset server stays silent.
func (s *server) software() *softwareInfo {
	if s.cfg.SoftwareVersion == "" || s.cfg.SoftwareURL == "" {
		return nil
	}
	return &softwareInfo{
		Version:            s.cfg.SoftwareVersion,
		URL:                s.cfg.SoftwareURL,
		SHA256:             s.cfg.SoftwareSHA256,
		Size:               s.cfg.SoftwareSize,
		Signature:          s.cfg.SoftwareSignature,
		PublisherKeyID:     s.cfg.SoftwarePublisherKeyID,
		PublisherSignature: s.cfg.SoftwarePublisherSignature,
	}
}

// rendezvousConfig returns the pushed failover list and its serial. Both are
// zero when the operator did not configure one.
func (s *server) rendezvousConfig() (int64, []string) {
	if s.cfg.Rendezvous == nil {
		return 0, nil
	}
	return s.cfg.Rendezvous.Snapshot()
}

func (s *server) health(w http.ResponseWriter, _ *http.Request) {
	w.Header().Set("Content-Type", "text/plain; charset=utf-8")
	io.WriteString(w, "ok\n")
}

func (s *server) stats(w http.ResponseWriter, r *http.Request) {
	if _, _, ok := s.consoleActor(w, r, consoleRead, account.TokenResourceOps); !ok {
		return
	}
	out := map[string]any{
		"hosts":         s.cfg.Registry.Count(),
		"identities":    s.cfg.Registry.IdentityCount(),
		"relay_only":    s.relayOnly(),
		"relay":         s.cfg.Relay.Stats(),
		"relay_servers": s.relayServers(),
	}
	if s.cfg.Blocker != nil {
		out["registration_blocked"] = s.cfg.Blocker.Stats()
	}
	if s.cfg.RegisterThrottle != nil {
		out["registration_throttle"] = s.cfg.RegisterThrottle.Stats()
	}
	if s.cfg.PunchLog != nil {
		out["punch_requests"] = s.cfg.PunchLog.Stats()
	}
	if s.cfg.IPChanges != nil {
		out["ip_changes"] = s.cfg.IPChanges.Stats()
	}
	if s.cfg.RelayPool != nil {
		out["relay_nodes"] = s.cfg.RelayPool.Status()
	}
	if serial, servers := s.rendezvousConfig(); len(servers) > 0 {
		out["config_serial"] = serial
		out["rendezvous_servers"] = servers
	}
	writeJSON(w, http.StatusOK, out)
}

// instrument applies the per-IP limiter and records request counters. The
// endpoint label comes from the mux pattern, so cardinality stays bounded.
func (s *server) instrument(next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		start := time.Now()
		span := s.cfg.Tracer.Begin(w, r)
		s.inFlight.Add(1)
		defer s.inFlight.Add(-1)
		if !s.cfg.Limiter.Allow(s.clientIP(r)) {
			s.mu.Lock()
			s.rateLimited++
			s.mu.Unlock()
			w.Header().Set("Retry-After", "1")
			writeError(w, http.StatusTooManyRequests, "too many requests; retry later")
			s.record(r, http.StatusTooManyRequests, time.Since(start))
			s.cfg.Tracer.End(span, r, http.StatusTooManyRequests)
			return
		}
		rec := &statusRecorder{ResponseWriter: w, status: http.StatusOK}
		next.ServeHTTP(rec, r)
		s.record(r, rec.status, time.Since(start))
		s.cfg.Tracer.End(span, r, rec.status)
	})
}

type statusRecorder struct {
	http.ResponseWriter
	status      int
	wroteHeader bool
}

func (r *statusRecorder) WriteHeader(status int) {
	if r.wroteHeader {
		return
	}
	r.wroteHeader = true
	r.status = status
	r.ResponseWriter.WriteHeader(status)
}

func (r *statusRecorder) Write(p []byte) (int, error) {
	if !r.wroteHeader {
		r.wroteHeader = true
	}
	return r.ResponseWriter.Write(p)
}

// Flush keeps streaming handlers streaming: without it the wrapper hides the
// server's http.Flusher and CSV exports buffer until the handler returns.
func (r *statusRecorder) Flush() {
	if f, ok := r.ResponseWriter.(http.Flusher); ok {
		f.Flush()
	}
}

// Unwrap lets http.ResponseController reach the server's response writer, so
// upload handlers can extend their read and write deadlines.
func (r *statusRecorder) Unwrap() http.ResponseWriter { return r.ResponseWriter }

func (s *server) record(r *http.Request, status int, took time.Duration) {
	endpoint := r.Pattern
	if endpoint == "" {
		endpoint = "other"
	}
	key := endpoint + "\x00" + strconv.Itoa(status)
	seconds := took.Seconds()
	s.mu.Lock()
	s.requests[key]++
	s.durationSum[endpoint] += seconds
	s.durationCount[endpoint]++
	buckets := s.durationBuckets[endpoint]
	if buckets == nil {
		buckets = make([]uint64, len(httpDurationBuckets))
		s.durationBuckets[endpoint] = buckets
	}
	for i, bound := range httpDurationBuckets {
		if seconds <= bound {
			buckets[i]++
		}
	}
	s.mu.Unlock()
}

func (s *server) relayHostFor(host registry.Host) string {
	if host.RelayHost != "" {
		return host.RelayHost
	}
	return s.cfg.RelayHost
}

// relayHostForViewer picks the relay host a viewer should dial. A viewer on the
// server's LAN dials the local address of a local lease so it never depends on
// NAT hairpin; a standalone node lease keeps its own host.
func (s *server) relayHostForViewer(host registry.Host, lan bool) string {
	if lan && host.RelayNode == "" && s.cfg.LANLocalIP != "" {
		return s.cfg.LANLocalIP
	}
	return s.relayHostFor(host)
}

// hostOnLAN reports whether any observed public candidate of the host falls
// inside the operator's LAN mask.
func (s *server) hostOnLAN(host registry.Host) bool {
	return s.cfg.LANMask.ContainsAddr(host.Candidate) || s.cfg.LANMask.ContainsAddr(host.CandidateV6)
}

// lanXOR is hbbs's peer_is_lan ^ is_lan: one peer inside the mask and the
// other outside cannot punch to each other, so both are forced onto the relay.
func (s *server) lanXOR(host registry.Host, viewerIP net.IP) bool {
	if !s.cfg.LANMask.Enabled() {
		return false
	}
	return s.hostOnLAN(host) != s.cfg.LANMask.Contains(viewerIP)
}

// localRelayForHost rewrites the register reply for a host on the server's
// LAN. A local lease is reachable on LANLocalIP, which avoids a hairpin
// through the public address; the public endpoints stay in relays as fallback.
func (s *server) localRelayForHost(host registry.Host, endpoint string, relays []string, carrier string) (string, []string, string) {
	if host.RelayNode != "" || s.cfg.LANLocalIP == "" {
		return endpoint, relays, carrier
	}
	_, port, err := net.SplitHostPort(endpoint)
	if err != nil {
		return endpoint, relays, carrier
	}
	local := net.JoinHostPort(s.cfg.LANLocalIP, port)
	relays = dedupe(append([]string{local}, relays...))
	if _, carrierPort, err := net.SplitHostPort(carrier); err == nil {
		carrier = net.JoinHostPort(s.cfg.LANLocalIP, carrierPort)
	}
	return local, relays, carrier
}

func (s *server) relayServers() []string {
	var addrs []string
	if s.cfg.RelayAddrs != nil {
		addrs = s.cfg.RelayAddrs.Addrs()
	} else if s.cfg.RelayHost != "" {
		addrs = []string{s.cfg.RelayHost}
	}
	if len(s.cfg.RelayExtra) > 0 {
		addrs = append(append([]string(nil), addrs...), s.cfg.RelayExtra...)
		addrs = dedupe(addrs)
	}
	if addrs == nil {
		addrs = []string{}
	}
	return addrs
}

// relayEndpoints lists every address that reaches the lease's relay port. A
// standalone node advertises only its leased endpoint; the local manager can
// be reached through each configured host name, including a second family. A
// LAN viewer gets the local address first, with the public ones still listed.
func (s *server) relayEndpoints(host registry.Host, port int, lan bool) []string {
	primary := s.relayHostForViewer(host, lan)
	hosts := []string{primary}
	if host.RelayNode == "" {
		for _, addr := range s.relayServers() {
			if addr != primary {
				hosts = append(hosts, addr)
			}
		}
	}
	out := make([]string, 0, len(hosts))
	for _, addr := range hosts {
		out = append(out, net.JoinHostPort(addr, strconv.Itoa(port)))
	}
	return out
}

func (s *server) clientIP(r *http.Request) string {
	if s.cfg.ProxyHeader != "" {
		if raw := r.Header.Get(s.cfg.ProxyHeader); raw != "" {
			parts := strings.Split(raw, ",")
			for i := len(parts) - 1; i >= 0; i-- {
				if value := strings.TrimSpace(parts[i]); value != "" {
					return value
				}
			}
		}
	}
	host, _, err := net.SplitHostPort(r.RemoteAddr)
	if err != nil {
		return r.RemoteAddr
	}
	return host
}

func (s *server) metrics(w http.ResponseWriter, r *http.Request) {
	if !s.authorized(r) {
		writeError(w, http.StatusUnauthorized, "server key was not accepted")
		return
	}
	stats := s.cfg.Relay.Stats()
	var (
		assigned, online, busyPorts int
		toHost, toViewer, dropped   uint64
		udpBusy                     uint64
		tcpToHost, tcpToViewer      uint64
		tcpViewers, tcpBusy         uint64
	)
	for _, port := range stats.Ports {
		if port.HostID != "" {
			assigned++
		}
		if port.HostOnline {
			online++
		}
		if port.Viewer != "" {
			busyPorts++
		}
		toHost += port.ToHost
		toViewer += port.ToViewer
		dropped += port.Dropped
		udpBusy += port.Busy
		tcpToHost += port.TCPToHost
		tcpToViewer += port.TCPToViewer
		tcpViewers += port.TCPViewers
		tcpBusy += port.TCPBusy
	}

	var b strings.Builder
	gauge := func(name, help string, value any) {
		fmt.Fprintf(&b, "# HELP %s %s\n# TYPE %s gauge\n%s %v\n", name, help, name, name, value)
	}
	counter := func(name, help, labels string, value any) {
		fmt.Fprintf(&b, "# HELP %s %s\n# TYPE %s counter\n%s%s %v\n", name, help, name, name, labels, value)
	}
	counterPair := func(name, help string, aLabel string, a any, bLabel string, bValue any) {
		fmt.Fprintf(&b, "# HELP %s %s\n# TYPE %s counter\n%s{%s} %v\n%s{%s} %v\n",
			name, help, name, name, aLabel, a, name, bLabel, bValue)
	}

	fmt.Fprintf(&b, "# HELP chast_server_info Build information.\n# TYPE chast_server_info gauge\nchast_server_info{version=%q,tls=%q} 1\n",
		apiVer, strconv.FormatBool(s.cfg.TLS))
	gauge("chast_uptime_seconds", "Seconds since the API process started.", fmt.Sprintf("%.3f", time.Since(s.started).Seconds()))
	gauge("chast_hosts", "Live host leases.", s.cfg.Registry.Count())
	gauge("chast_identities", "Permanent ID to public-key bindings.", s.cfg.Registry.IdentityCount())
	gauge("chast_server_relay_only", "Whether the server hides direct candidates.", boolFloat(s.relayOnly()))
	gauge("chast_relay_ports_assigned", "Relay ports bound to a host.", assigned)
	gauge("chast_relay_ports_host_online", "Relay ports with a host link or recent traffic.", online)
	gauge("chast_relay_ports_busy", "Relay ports with a live viewer.", busyPorts)
	gauge("chast_punch_udp_read_buffer_bytes", "Kernel-reported SO_RCVBUF of the rendezvous socket; 0 means the default.", s.cfg.PunchReadBuffer)
	gauge("chast_relay_udp_read_buffer_bytes", "Smallest kernel-reported SO_RCVBUF across relay sockets; 0 means the default.", stats.ReadBuffer)
	counterPair("chast_relay_bytes_total", "UDP relay bytes.", `direction="to_host"`, toHost, `direction="to_viewer"`, toViewer)
	counter("chast_relay_datagrams_dropped_total", "Datagrams dropped by the UDP relay.", "", dropped)
	counter("chast_relay_busy_total", "UDP relay viewers refused because the port was busy.", "", udpBusy)
	counterPair("chast_relay_tcp_bytes_total", "Per-port carrier bytes.", `direction="to_host"`, tcpToHost, `direction="to_viewer"`, tcpToViewer)
	counter("chast_relay_tcp_viewers_total", "Per-port carrier viewers attached.", "", tcpViewers)
	counter("chast_relay_tcp_busy_total", "Per-port carrier viewers refused because the port was busy.", "", tcpBusy)

	policy := stats.Policy
	gauge("chast_relay_single_bandwidth_bps", "Per-session relay bandwidth limit in bits per second.", policy.SingleBandwidthBps)
	gauge("chast_relay_total_bandwidth_bps", "Process-wide relay bandwidth limit in bits per second.", policy.TotalBandwidthBps)
	gauge("chast_relay_blacklist_speed_bps", "Relay bandwidth for blacklisted addresses in bits per second.", policy.BlacklistSpeedBps)
	gauge("chast_relay_policy_blacklist", "Addresses limited to the blacklist speed.", policy.Blacklist)
	gauge("chast_relay_policy_blocklist", "Addresses whose viewers are disconnected.", policy.Blocklist)
	gauge("chast_relay_policy_sessions", "Relay sessions under policy accounting.", policy.Sessions)
	counter("chast_relay_limited_bytes_total", "Relay bytes delayed or dropped by a bandwidth limit.", "", policy.LimitedBytes)
	counterPair("chast_relay_rate_dropped_total", "UDP datagrams dropped by the bandwidth limit.",
		`unit="datagrams"`, policy.RateDroppedDatagrams, `unit="bytes"`, policy.RateDroppedBytes)
	counter("chast_relay_blocked_sessions_total", "Relay sessions refused because the address was blocklisted.", "", policy.BlockedSessions)
	counter("chast_relay_downgraded_sessions_total", "Relay sessions downgraded to the blacklist speed.", "", policy.DowngradedSessions)

	if s.cfg.PunchLog != nil {
		punch := s.cfg.PunchLog.Stats()
		counter("chast_punch_requests_total", "Coordinated punch requests offered to the audit log.", "", punch.Total)
		counter("chast_punch_requests_deduped_total", "Punch requests suppressed by the same-peer dedupe window.", "", punch.Deduped)
		gauge("chast_punch_log_entries", "Punch requests currently retained.", punch.Stored)
	}
	if s.cfg.Blocker != nil {
		blocked := s.cfg.Blocker.Stats()
		counterPair("chast_register_blocked_total", "Registration attempts rejected per client IP.",
			`reason="rate"`, blocked.RateBlocked, `reason="ids"`, blocked.IDBlocked)
		gauge("chast_registration_tracked_ips", "Client addresses tracked by the registration blocker.", blocked.TrackedIPs)
	}
	if s.cfg.RegisterThrottle != nil {
		throttle := s.cfg.RegisterThrottle.Stats()
		counter("chast_register_id_throttled_total", "Signed registrations refused because one id renewed too often.", "", throttle.Throttled)
		gauge("chast_registration_tracked_ids", "Host ids tracked by the per-id registration throttle.", throttle.TrackedIDs)
	}
	if s.cfg.IPChanges != nil {
		changes := s.cfg.IPChanges.Stats()
		counter("chast_ip_change_events_total", "Authenticated public address changes observed.", "", changes.Changes)
		gauge("chast_ip_change_tracked", "Hosts with more than one address in the current IP-change window.", changes.Tracked)
	}
	gauge("chast_relay_servers", "Relay endpoints advertised to hosts.", len(s.relayServers()))
	relayNodes, relayNodesHealthy := 0, 0
	if s.cfg.RelayPool != nil {
		nodes := s.cfg.RelayPool.Status()
		relayNodes, relayNodesHealthy = len(nodes.Nodes), nodes.Healthy
	}
	gauge("chast_relay_nodes", "Standalone relay nodes configured.", relayNodes)
	gauge("chast_relay_nodes_healthy", "Standalone relay nodes currently healthy.", relayNodesHealthy)
	if shared := stats.SharedCarrier; shared != nil {
		gauge("chast_carrier_hosts", "Shared carrier host links.", shared.Hosts)
		counter("chast_carrier_host_links_total", "Shared carrier host links established.", "", shared.HostLinks)
		gauge("chast_carrier_viewers", "Shared carrier viewers attached.", shared.Viewers)
		counter("chast_carrier_busy_total", "Shared carrier viewers refused because the host was busy.", "", shared.Busy)
		counter("chast_carrier_rejected_total", "Shared carrier handshakes rejected.", "", shared.Rejected)
		counter("chast_carrier_blocked_total", "Shared carrier viewers refused because the address was blocklisted.", "", shared.Blocked)
		counterPair("chast_carrier_bytes_total", "Shared carrier bytes.", `direction="to_host"`, shared.ToHostBytes, `direction="to_viewer"`, shared.ToViewerBytes)
	}

	s.mu.Lock()
	rateLimited := s.rateLimited
	leaseMissing := s.relayLeaseMissing
	requests := make(map[string]uint64, len(s.requests))
	for key, value := range s.requests {
		requests[key] = value
	}
	sums := make(map[string]float64, len(s.durationSum))
	counts := make(map[string]uint64, len(s.durationCount))
	buckets := make(map[string][]uint64, len(s.durationBuckets))
	for key, value := range s.durationSum {
		sums[key] = value
	}
	for key, value := range s.durationCount {
		counts[key] = value
	}
	for key, value := range s.durationBuckets {
		buckets[key] = append([]uint64(nil), value...)
	}
	s.mu.Unlock()

	inFlight := s.inFlight.Load()
	fmt.Fprintf(&b, "# HELP chast_http_requests_in_flight API requests currently being served.\n# TYPE chast_http_requests_in_flight gauge\nchast_http_requests_in_flight %d\n", inFlight)
	counter("chast_http_rate_limited_total", "API requests rejected by the per-IP limiter.", "", rateLimited)
	counter("chast_relay_lease_missing_total",
		"Registrations kept online without a relay lease because the local pool was exhausted.", "", leaseMissing)

	keys := make([]string, 0, len(requests))
	for key := range requests {
		keys = append(keys, key)
	}
	sort.Strings(keys)
	fmt.Fprintf(&b, "# HELP chast_http_requests_total API requests by endpoint and status.\n# TYPE chast_http_requests_total counter\n")
	for _, key := range keys {
		endpoint, code, _ := strings.Cut(key, "\x00")
		fmt.Fprintf(&b, "chast_http_requests_total{endpoint=%q,code=%q} %d\n", endpoint, code, requests[key])
	}

	endpoints := make([]string, 0, len(sums))
	for endpoint := range sums {
		endpoints = append(endpoints, endpoint)
	}
	sort.Strings(endpoints)
	fmt.Fprintf(&b, "# HELP chast_http_request_duration_seconds API request duration.\n# TYPE chast_http_request_duration_seconds histogram\n")
	for _, endpoint := range endpoints {
		observed := buckets[endpoint]
		for i, bound := range httpDurationBuckets {
			var count uint64
			if i < len(observed) {
				count = observed[i]
			}
			fmt.Fprintf(&b, "chast_http_request_duration_seconds_bucket{endpoint=%q,le=%q} %d\n",
				endpoint, strconv.FormatFloat(bound, 'g', -1, 64), count)
		}
		fmt.Fprintf(&b, "chast_http_request_duration_seconds_bucket{endpoint=%q,le=\"+Inf\"} %d\n",
			endpoint, counts[endpoint])
		fmt.Fprintf(&b, "chast_http_request_duration_seconds_sum{endpoint=%q} %.6f\n", endpoint, sums[endpoint])
		fmt.Fprintf(&b, "chast_http_request_duration_seconds_count{endpoint=%q} %d\n", endpoint, counts[endpoint])
	}

	if s.cfg.Tracer != nil {
		gauge("chast_trace_queue_depth", "Spans waiting for the OTLP exporter.", s.cfg.Tracer.QueueDepth())
		gauge("chast_trace_queue_capacity", "OTLP exporter queue capacity.", s.cfg.Tracer.QueueCapacity())
		counter("chast_trace_spans_dropped_total", "Spans discarded because the OTLP queue was full.", "", s.cfg.Tracer.DroppedSpans())
	}
	dbmetric.Default.WritePrometheus(&b)

	w.Header().Set("Content-Type", "text/plain; version=0.0.4; charset=utf-8")
	w.WriteHeader(http.StatusOK)
	_, _ = io.WriteString(w, b.String())
}

func (s *server) binding(host registry.Host, now time.Time) (string, error) {
	if s.cfg.Identity == nil || host.PublicKey == "" {
		return "", nil
	}
	pub, err := identity.ParsePublicKey(host.PublicKey)
	if err != nil {
		return "", err
	}
	return s.cfg.Identity.SignHostBinding(host.ID, pub, host.Fingerprint, now)
}

func (s *server) relayOnly() bool {
	return s.cfg.RelayOnly != nil && s.cfg.RelayOnly.Load()
}

func (s *server) transport(host registry.Host, carrierLinked, direct bool) string {
	if direct {
		return "direct"
	}
	if carrierLinked && host.CarrierToken != "" && s.carrierEndpoint(host) != "" {
		return "carrier"
	}
	if host.RelayPort != 0 {
		return "relay"
	}
	return ""
}

// carrierEndpoint names the shared carrier a viewer should dial. A remote
// lease carries its own endpoint; a local lease uses the relay host assigned
// to this host.
func (s *server) carrierEndpoint(host registry.Host) string {
	return s.carrierEndpointFor(host, false)
}

func (s *server) carrierEndpointFor(host registry.Host, lan bool) string {
	if host.RelayNode != "" {
		return host.Carrier
	}
	if s.cfg.Relay == nil || host.RelayPort == 0 {
		return ""
	}
	port := s.cfg.Relay.CarrierPort()
	if port == 0 {
		return ""
	}
	return net.JoinHostPort(s.relayHostForViewer(host, lan), strconv.Itoa(port))
}

// carrierEndpointV6 names the IPv6 endpoint of the same shared carrier. A
// remote lease carries its own; a local lease uses CarrierV6Host when the
// local relay has an IPv6 carrier listener.
func (s *server) carrierEndpointV6(host registry.Host) string {
	if host.RelayNode != "" {
		return host.CarrierV6
	}
	if s.cfg.Relay == nil || host.RelayPort == 0 {
		return ""
	}
	return s.localCarrierV6()
}

// assignRelay gives a host a relay lease, preferring standalone relay nodes.
// When every node is unavailable it falls back to the in-process relay so a
// single-node outage does not stop new sessions, matching hbbs's relay list
// with chast's local fallback.
func (s *server) assignRelay(id, publicKey string, host registry.Host, region string) (string, []string, string, string, error) {
	if s.cfg.RelayPool != nil {
		// The node lease outlives the host lease so a brief hbbs outage does
		// not tear down a working relay path. A host that moves networks is
		// leased a node in its new region on the next registration.
		lease, err := s.cfg.RelayPool.Provision(id, publicKey, host.CarrierToken, host.Managed, 2*s.cfg.TTL, host.RelayNode, region)
		if err == nil {
			nodeHost, _, splitErr := splitRelayEndpoint(lease.Relay)
			if splitErr == nil {
				s.moveRelayLease(id, host, lease.Node)
				s.cfg.Registry.SetRemoteRelay(id, lease.Node, lease.Port, nodeHost, lease.Carrier, lease.CarrierV6)
				return lease.Relay, []string{lease.Relay}, lease.Carrier, lease.CarrierV6, nil
			}
			err = splitErr
			s.cfg.RelayPool.ReleaseAsync(lease.Node, id)
		}
		s.cfg.Logger.Warn("relay node unavailable; falling back to the local relay",
			"id", id, "preferred", host.RelayNode, "error", err)
		if host.RelayNode != "" {
			s.cfg.RelayPool.ReleaseAsync(host.RelayNode, id)
		}
	}
	endpoint, relays, err := s.assignLocalRelay(id, host)
	if err != nil {
		return "", nil, "", "", err
	}
	relayHost, _, _ := splitRelayEndpoint(endpoint)
	return endpoint, relays, s.localCarrier(relayHost), s.localCarrierV6(), nil
}

// moveRelayLease frees whatever the previous registration owned. A lease on
// the same node is left alone so a renewal keeps its port and viewer.
func (s *server) moveRelayLease(id string, previous registry.Host, node string) {
	switch {
	case previous.RelayNode == "":
		if previous.RelayPort != 0 && s.cfg.Relay != nil {
			s.cfg.Relay.Release(id)
		}
	case previous.RelayNode != node:
		s.cfg.RelayPool.ReleaseAsync(previous.RelayNode, id)
	}
}

func (s *server) assignLocalRelay(id string, host registry.Host) (string, []string, error) {
	if s.cfg.Relay == nil {
		return "", nil, errors.New("no relay manager is configured")
	}
	port, err := s.cfg.Relay.Allocate(id)
	if err != nil {
		return "", nil, err
	}
	previous := ""
	if host.RelayNode == "" {
		// Keep a local lease on its advertised address across renewals.
		previous = host.RelayHost
	}
	assigned := ""
	var hosts []string
	if s.cfg.RelayAddrs != nil {
		assigned, hosts = s.cfg.RelayAddrs.AssignFrom(previous)
	} else {
		assigned = s.cfg.RelayHost
		if assigned != "" {
			hosts = []string{assigned}
		}
	}
	if assigned == "" {
		s.cfg.Relay.Release(id)
		return "", nil, errors.New("no relay host is configured")
	}
	s.cfg.Registry.SetRelay(id, port, assigned)
	portText := strconv.Itoa(port)
	if len(s.cfg.RelayExtra) > 0 {
		hosts = append(append([]string(nil), hosts...), s.cfg.RelayExtra...)
		hosts = dedupe(hosts)
	}
	relays := make([]string, 0, len(hosts))
	for _, relayHost := range hosts {
		relays = append(relays, net.JoinHostPort(relayHost, portText))
	}
	return net.JoinHostPort(assigned, portText), relays, nil
}

func (s *server) localCarrier(relayHost string) string {
	if s.cfg.Relay == nil || relayHost == "" {
		return ""
	}
	port := s.cfg.Relay.CarrierPort()
	if port == 0 {
		return ""
	}
	return net.JoinHostPort(relayHost, strconv.Itoa(port))
}

// localCarrierV6 advertises the local carrier's IPv6 listener. Without an
// explicit CarrierV6Host there is no safe address to publish: the bound
// address may be a wildcard or loopback.
func (s *server) localCarrierV6() string {
	if s.cfg.Relay == nil || s.cfg.CarrierV6Host == "" {
		return ""
	}
	port := s.cfg.Relay.CarrierPort()
	if port == 0 || s.cfg.Relay.CarrierV6Addr() == "" {
		return ""
	}
	return net.JoinHostPort(strings.Trim(s.cfg.CarrierV6Host, "[]"), strconv.Itoa(port))
}

func splitRelayEndpoint(endpoint string) (string, int, error) {
	host, portText, err := net.SplitHostPort(endpoint)
	if err != nil {
		return "", 0, fmt.Errorf("relay endpoint %q: %w", endpoint, err)
	}
	port, err := strconv.Atoi(portText)
	if err != nil || port <= 0 || port > 65535 {
		return "", 0, fmt.Errorf("relay endpoint %q has an invalid port", endpoint)
	}
	return host, port, nil
}

func boolFloat(v bool) float64 {
	if v {
		return 1
	}
	return 0
}

// bearerMatches reports whether the request presents stored as its Bearer
// token. An empty stored credential never matches.
func bearerMatches(stored string, r *http.Request) bool {
	if stored == "" {
		return false
	}
	header := r.Header.Get("Authorization")
	const prefix = "Bearer "
	if !strings.HasPrefix(header, prefix) {
		return false
	}
	got := strings.TrimSpace(header[len(prefix):])
	return subtle.ConstantTimeCompare([]byte(got), []byte(stored)) == 1
}

func (s *server) authorized(r *http.Request) bool {
	if s.cfg.ServerKey == "" {
		return true
	}
	return bearerMatches(s.cfg.ServerKey, r)
}

// Open registration does not grant operator privileges.
func (s *server) serverKeyAuthorized(r *http.Request) bool {
	return bearerMatches(s.cfg.ServerKey, r)
}

// hostAuthorized accepts the credential installed on controlled machines.
// A link key must never reach registration or host audit.
func (s *server) hostAuthorized(r *http.Request) bool {
	if s.cfg.HostKey == "" {
		return s.authorized(r)
	}
	return bearerMatches(s.cfg.HostKey, r) || s.serverKeyAuthorized(r)
}

func decodeBody(w http.ResponseWriter, r *http.Request, dst any) error {
	defer r.Body.Close()
	dec := json.NewDecoder(http.MaxBytesReader(w, r.Body, maxBody))
	dec.DisallowUnknownFields()
	if err := dec.Decode(dst); err != nil {
		return fmt.Errorf("invalid JSON: %w", err)
	}
	if dec.More() {
		return errors.New("invalid JSON: trailing data")
	}
	return nil
}

func writeJSON(w http.ResponseWriter, status int, v any) {
	w.Header().Set("Content-Type", "application/json; charset=utf-8")
	w.WriteHeader(status)
	enc := json.NewEncoder(w)
	enc.SetEscapeHTML(false)
	_ = enc.Encode(v)
}

func writeError(w http.ResponseWriter, status int, text string) {
	writeJSON(w, status, map[string]string{"error": text})
}

func dedupe(values []string) []string {
	seen := make(map[string]struct{}, len(values))
	out := values[:0]
	for _, value := range values {
		if value == "" {
			continue
		}
		if _, ok := seen[value]; ok {
			continue
		}
		seen[value] = struct{}{}
		out = append(out, value)
	}
	return out
}
