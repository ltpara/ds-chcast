// Package agent runs the two tunnel endpoints. The host agent registers the
// machine, maintains its NAT mapping with keepalives, and forwards datagrams
// between chast-host and whichever path a viewer chose. The viewer agent makes
// the opposite choice: direct first when it is asked to, relay when the direct
// path stays silent.
package agent

import (
	"bufio"
	"context"
	"crypto/ed25519"
	"crypto/tls"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log/slog"
	"math/rand/v2"
	"net"
	"net/http"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/ltpara/ds-chcast/server/internal/acl"
	"github.com/ltpara/ds-chcast/server/internal/carrier"
	"github.com/ltpara/ds-chcast/server/internal/identity"
	"github.com/ltpara/ds-chcast/server/internal/netproxy"
	"github.com/ltpara/ds-chcast/server/internal/updater"
	"github.com/ltpara/ds-chcast/server/internal/upnp"
	"github.com/ltpara/ds-chcast/server/internal/wake"
	"github.com/ltpara/ds-chcast/server/internal/wire"
	"github.com/ltpara/ds-chcast/server/internal/wol"
)

type HostConfig struct {
	ServerURL string
	// Servers seeds the failover list before the first registration. The
	// server's pushed list replaces it after a successful reply.
	Servers   []string
	ServerKey string
	// HostKey is the registration and host-audit credential installed on
	// controlled machines. Empty reuses ServerKey.
	HostKey string
	// TLS configures HTTPS to the rendezvous API: a private CA bundle, a
	// client certificate for mTLS, or both. Nil uses the system roots.
	TLS *tls.Config
	// Proxy routes the HTTP control plane, update download and the relay
	// carrier link through an outbound proxy. Inbound UDP paths are unchanged.
	Proxy *netproxy.Proxy
	// ServerPublicKey pins the rendezvous server identity. When set, the
	// registration reply must contain a valid server-signed host binding.
	ServerPublicKey string
	// PublisherPublicKeys pins the release publisher keys. When non-empty,
	// every update notice must carry a matching publisher key id and signature.
	// More than one key is allowed during rotation.
	PublisherPublicKeys []string
	// RequirePublisherSignature refuses updates without a publisher signature.
	// It is implied by PublisherPublicKeys and rejects a notice that carries
	// none instead of silently downgrading.
	RequirePublisherSignature bool
	ID                        string
	Key                       string
	// OldID is the previous rendezvous id when the operator changed it. The
	// agent proves ownership with its host key and the server moves the
	// durable identity instead of leaving the old peer orphaned.
	OldID       string
	Fingerprint string
	// LocalAddr is chast-host's QUIC listener, usually 127.0.0.1:4433.
	LocalAddr string
	// ListenAddr is the public-facing UDP socket used for all traffic.
	ListenAddr string
	// CarrierAddr is chast-host's local TCP carrier listener, usually
	// 127.0.0.1:(QUIC port + 1). Empty disables the relay's TCP carrier.
	CarrierAddr string
	Keepalive   time.Duration
	Logger      *slog.Logger
	// AuditSpool is a JSONL file chast-host appends inbound session and
	// finished-file events to. The agent signs each line with the host key and
	// posts it, so the spool works while the server is unreachable. Empty
	// disables forwarding.
	AuditSpool string
	// ControlRoleReceiptSpool is a directory of immutable, content-addressed
	// receipt snapshots published by the native host. The device agent signs
	// and uploads each snapshot, deleting it only after the server acknowledges
	// the idempotent write. Empty disables forwarding.
	ControlRoleReceiptSpool string
	// UploadRecordings explicitly enables consumption of immutable, atomically
	// written MP4 task manifests. Empty/disabled never scans the queue.
	UploadRecordings bool
	RecordingQueue   string
	// UPnP maps the public UDP socket on the local Internet Gateway Device and
	// reports that external port to the rendezvous service. It is opt-in
	// because it changes router state.
	UPnP bool
	// AutoUpdate stages and launches the installer advertised by the server.
	// It requires ServerPublicKey: without a pin the notice cannot be
	// verified, so the agent refuses to run a downloaded binary.
	AutoUpdate bool
	// UpdateDir is where the installer is staged. Empty uses an "updates"
	// directory beside the agent executable, which inherits its ACL.
	UpdateDir string
	// PolicyState is the machine file that caches the last registration
	// policy. The host process reads the same file as its managed marker, so
	// it must outlive the agent and be writable by both. Empty keeps the
	// policy in memory only.
	PolicyState string
	// AccessIssuer/AccessKeys are administrator-provided access-ticket pins.
	// Registration replies cannot install their own control-policy trust keys.
	AccessIssuer string
	AccessKeys   map[string]string
	// PolicyAck is the machine file the host writes after it accepted the
	// current policy version. The agent signs the server receipt only when
	// this file names the same policy instance. Empty disables receipts.
	PolicyAck string
	// LiveState is the machine file the native host writes with its current
	// viewer connections and disconnect receipts. The agent reads it, signs
	// snapshots and receipts, and keeps the command inbox in
	// "<LiveState>.commands" so a polled disconnect survives a crash. Empty
	// disables the live connection loop.
	LiveState string
	// WakeRelay makes this agent a cross-subnet Wake-on-LAN proxy: the server
	// may hand it jobs for targets whose last reported link shares an endpoint
	// with this machine's link. It is opt-in because it sends packets to
	// addresses outside this host.
	WakeRelay bool
	// WakeTargets overrides the broadcast destinations for diagnostics (for
	// example 127.0.0.1:9 to observe the packet locally). Empty uses the
	// directed broadcast of each IPv4 interface, which is also what the agent
	// reports to the server as its link.
	WakeTargets []string
	// OnInfo receives registration and viewer-path changes, starting with the
	// relay assigned by the server. It is called from the read or refresh
	// goroutine, so it must not block.
	OnInfo func(HostInfo)
	// OnRevoke receives control statements that end admitted sessions: a
	// policy version the host must apply, or an issuer key the server retired.
	// The embedding host must close matching managed sessions instead of
	// waiting for the 60-second ticket lease to lapse. It runs on the event
	// stream goroutine and must not block.
	OnRevoke func(RevokeEvent)
}

// RevokeEvent is one pushed control statement. Kind is "policy" (Policy is the
// new statement, nil when the device became unmanaged) or "revoke" (Kid names
// the retired issuer key).
type RevokeEvent struct {
	Kind   string        `json:"kind"`
	Kid    string        `json:"kid,omitempty"`
	Reason string        `json:"reason,omitempty"`
	Policy *DevicePolicy `json:"policy,omitempty"`
}

// HostInfo is a snapshot of the host agent for an embedding application.
// Path is "direct" or "relay" once a viewer has sent data; Viewer is the
// public address that data came from (the relay endpoint for a relayed
// viewer).
type HostInfo struct {
	ID     string `json:"id,omitempty"`
	Listen string `json:"listen,omitempty"`
	Punch  string `json:"punch,omitempty"`
	Relay  string `json:"relay,omitempty"`
	Viewer string `json:"viewer,omitempty"`
	Path   string `json:"path,omitempty"`
	// Transport is "tcp" while a punched TCP link carries the viewer and
	// "udp" for the direct and relay datagram paths.
	Transport string `json:"transport,omitempty"`
	// NAT is the classification derived from the mappings seen by the
	// rendezvous and relay ports: asymmetric, symmetric or unknown.
	NAT string `json:"nat,omitempty"`
	// UPnPPort is the external port mapped on the local gateway, zero when no
	// mapping is active.
	UPnPPort int `json:"upnp_port,omitempty"`
	// MigratedFrom is the old id the service moved to ID during this start.
	// Empty on ordinary registrations and renewals.
	MigratedFrom string `json:"migrated_from,omitempty"`
	// Policy is the managed-device statement from the latest registration.
	// Nil means the device is unmanaged and local authentication remains.
	Policy *DevicePolicy `json:"policy,omitempty"`
}

type HostAgent struct {
	routes localRoutes
	cfg    HostConfig
	// conn carries rendezvous, relay and viewer traffic; localOut exists only
	// when the local control address needs the other address family.
	conn         *net.UDPConn
	localOut     *net.UDPConn
	api          *apiClient
	servers      *serverPool
	log          *slog.Logger
	local        *net.UDPAddr
	carrier      *net.TCPAddr
	priv         ed25519.PrivateKey
	publicKey    string
	localAddrs   []string
	localAddrsV6 []string
	// selfV6 is this host's own IPv6 UDP endpoint for the punch socket. It is
	// reported with every keepalive so the rendezvous service can hand it to
	// viewers even when its own punch port is IPv4-only. Empty means no global
	// IPv6 route, in which case no viewer should be pointed here.
	selfV6 string

	ctx    context.Context
	cancel context.CancelFunc

	mu       sync.Mutex
	punch    *net.UDPAddr
	punch6   *net.UDPAddr
	relay    *net.UDPAddr
	relaySet []*net.UDPAddr
	refresh  time.Duration
	// sharedCarrier and sharedCarrierV6 are the server-wide carrier endpoints
	// advertised by the registration reply. When set they replace the per-port
	// relay carrier; the agent prefers the address family it can reach.
	sharedCarrier   string
	sharedCarrierV6 string
	// sharedCarrierToken is reissued on every lease; the host keeps it for
	// diagnostics only, viewers receive it from their own lookup.
	sharedCarrierToken string
	// viewer and viewerPath describe the last path that delivered data. They
	// are reported to the embedding UI; unlike remote they are not used for
	// forwarding.
	viewer     *net.UDPAddr
	viewerPath string
	// viewerTransport is "udp" for the datagram paths and "tcp" while a
	// punched link is live. tcpViewer is that link's peer address; a UDP
	// report received meanwhile must not hide the transport actually in use.
	viewerTransport string
	tcpViewer       string
	lastInfo        string
	// migratedFrom is set once at start, when the registration moved an old
	// identity. It is never updated by renewals.
	migratedFrom string
	// softwareSeen remembers the last advertised update version so a renewal
	// every few seconds does not repeat the same notice.
	softwareSeen string
	// policy is the last managed-device statement from a registration reply.
	// Nil means unmanaged; only the embedding host can enforce it.
	policy               *DevicePolicy
	policyMu             sync.Mutex
	controlVerifier      *acl.Verifier
	controlGuard         acl.ControlPolicyGuard
	controlRaw           string
	policyWrite          func(string, *DevicePolicy, time.Time) error
	controlNotifyPending bool // repaired journal still needs a native notification
	controlEventsV2      bool
	// journalOnDisk is the control-policy journal content last read or
	// written under the writer lock; an identical update skips the rewrite.
	journalOnDisk *DevicePolicy
	// policyErrLogged is the last logged policy failure, so a renewal every
	// few seconds does not repeat the same warning. Guarded by mu.
	policyErrLogged string
	// policySaved reports whether PolicyState already matches policy. A failed
	// write stays unsaved so the next registration retries instead of
	// pretending the managed marker is durable.
	policySaved bool
	// receiptVersion is the policy version whose receipt the server accepted.
	// Zero means none; a new policy version triggers another report.
	receiptVersion uint32
	// receiptTried is the version a receipt is in flight for, so a rapid
	// renewal cannot post the same acknowledgement twice.
	receiptTried uint32
	// updatesTried keeps the versions this process already staged or
	// rejected, so a flapping server cannot loop the download.
	updatesTried map[string]bool
	// launchUpdate starts a staged installer. Nil uses updater.Launch; tests
	// replace it to prove a rejected update never reaches the launcher.
	launchUpdate func(string) error
	// wakeSeen remembers successfully relayed wake job ids so repeated delivery
	// or a failed-over server does not broadcast twice.
	wakeSeen map[string]bool
	// observedPunch and observedRelay are this host's public mappings as seen
	// by the rendezvous port and by its relay port. Comparing them classifies
	// the NAT without a second server.
	observedPunch *net.UDPAddr
	observedRelay *net.UDPAddr
	natType       string
	upnpPort      int
	// relayHintNonce is the punch whose relay decision was already sent, so a
	// repeated punch notification does not duplicate the control datagram.
	relayHintNonce string

	// remote is guarded by mu: both read loops use it. It is the source of the
	// last datagram that came from a viewer path (direct or via the relay).
	remote *net.UDPAddr
	// punchPeers are viewer addresses the rendezvous service asked this host
	// to punch, with an expiry. Only these, the current remote and relay
	// endpoints may become the forwarding target, so one stray datagram
	// cannot steal the return path.
	punchPeers map[string]time.Time
	// punchSessions holds the running probe round per viewer address. A round
	// ends on the viewer's first real packet, matching RustDesk's listener.
	punchSessions map[string]chan struct{}
	// tcpPunch is the rendezvous service's TCP punch coordination endpoint.
	// tcpPunches bounds the host-side punch goroutines by nonce; tcpLinks are
	// the live punched viewers, closed on shutdown so their routes end too.
	tcpPunch         *net.TCPAddr
	tcpPunches       map[string]time.Time
	tcpPunchRunning  int
	tcpLinks         map[net.Conn]string
	controlConn      net.Conn
	controlServerKey string
	controlReady     chan struct{}
	controlOnce      sync.Once

	keepaliveOnce  sync.Once
	relayOnce      sync.Once
	carrierOnce    sync.Once
	keepaliveReady chan struct{}
	relayReady     chan struct{}
	carrierReady   chan struct{}
}

func StartHost(parent context.Context, cfg HostConfig) (*HostAgent, error) {
	if cfg.ServerURL == "" || cfg.ID == "" || len(cfg.Key) < 8 {
		return nil, fmt.Errorf("host agent needs --server, --id and a --key of at least 8 characters")
	}
	if cfg.Keepalive <= 0 {
		cfg.Keepalive = 10 * time.Second
	}
	if cfg.Logger == nil {
		cfg.Logger = slog.Default()
	}
	if cfg.ServerPublicKey != "" {
		if _, err := identity.ParsePublicKey(cfg.ServerPublicKey); err != nil {
			return nil, fmt.Errorf("--server-pubkey: %w", err)
		}
	}
	if cfg.AutoUpdate && cfg.ServerPublicKey == "" {
		return nil, fmt.Errorf("--auto-update needs --server-pubkey so the update notice can be verified")
	}
	if cfg.UploadRecordings && strings.TrimSpace(cfg.RecordingQueue) == "" {
		return nil, fmt.Errorf("--upload-recordings needs --recording-queue")
	}
	if cfg.UploadRecordings && !filepath.IsAbs(cfg.RecordingQueue) {
		return nil, fmt.Errorf("--recording-queue must be an absolute directory")
	}
	publisherKeys, err := identity.ParsePublisherKeys(cfg.PublisherPublicKeys)
	if err != nil {
		return nil, fmt.Errorf("--publisher-pubkey: %w", err)
	}
	if cfg.RequirePublisherSignature && len(publisherKeys) == 0 {
		return nil, fmt.Errorf("--require-publisher-signature needs --publisher-pubkey")
	}
	// A trust misconfiguration only disables control-policy delivery: the
	// native host verifies role policies itself and denies v2 tickets until a
	// valid one arrives, while relay, punch and base policy keep working.
	controlVerifier, err := newControlPolicyVerifier(cfg)
	if err != nil {
		cfg.Logger.Warn("control-policy delivery disabled: access-ticket trust is misconfigured; fix --access-issuer/--access-pin",
			"id", cfg.ID, "error", err)
		controlVerifier = nil
	}
	servers, err := newServerPool(cfg.ServerURL, cfg.Servers)
	if err != nil {
		return nil, fmt.Errorf("rendezvous servers: %w", err)
	}
	privateKey := identity.PrivateKeyFromSecret(cfg.Key)
	publicKey := identity.PublicKeyText(privateKey.Public().(ed25519.PublicKey))
	local, err := resolveUDP(cfg.LocalAddr)
	if err != nil || local == nil {
		return nil, fmt.Errorf("local chast-host address: %v", err)
	}
	listen, err := net.ResolveUDPAddr("udp", cfg.ListenAddr)
	if err != nil {
		return nil, fmt.Errorf("listen address %q: %w", cfg.ListenAddr, err)
	}
	conn, err := net.ListenUDP("udp", listen)
	if err != nil && listen.IP != nil && listen.IP.To4() == nil && listen.IP.IsUnspecified() {
		// The default listen address is the IPv6 wildcard so one socket can
		// carry both families. A host without IPv6 still needs to serve IPv4.
		cfg.Logger.Warn("IPv6 listen unavailable; falling back to IPv4 only",
			"address", cfg.ListenAddr, "error", err)
		conn, err = net.ListenUDP("udp4", &net.UDPAddr{IP: net.IPv4zero, Port: listen.Port})
	}
	if err != nil {
		return nil, fmt.Errorf("listen %s: %w", cfg.ListenAddr, err)
	}
	localOut, err := localForwardConn(conn, local)
	if err != nil {
		cfg.Logger.Warn("local forwarding stays on the punch socket", "error", err)
	}
	var carrierAddr *net.TCPAddr
	if cfg.CarrierAddr != "" {
		carrierAddr, err = net.ResolveTCPAddr("tcp", cfg.CarrierAddr)
		if err != nil || carrierAddr == nil {
			cfg.Logger.Warn("carrier link disabled: bad local carrier address",
				"address", cfg.CarrierAddr, "error", err)
			carrierAddr = nil
		}
	}

	ctx, cancel := context.WithCancel(parent)
	localAddrs, localAddrsV6 := splitByFamily(localCandidates(conn.LocalAddr().(*net.UDPAddr)))
	selfV6 := selfV6Endpoint(conn.LocalAddr().(*net.UDPAddr), nil)
	h := &HostAgent{
		cfg:             cfg,
		conn:            conn,
		localOut:        localOut,
		api:             newAPIClient(servers.Current(), hostAPIKey(cfg), cfg.TLS, cfg.Proxy),
		servers:         servers,
		log:             cfg.Logger.With("agent", "host", "id", cfg.ID),
		local:           local,
		carrier:         carrierAddr,
		priv:            privateKey,
		publicKey:       publicKey,
		localAddrs:      localAddrs,
		localAddrsV6:    localAddrsV6,
		selfV6:          selfV6,
		ctx:             ctx,
		cancel:          cancel,
		refresh:         20 * time.Second,
		punchPeers:      make(map[string]time.Time),
		keepaliveReady:  make(chan struct{}),
		relayReady:      make(chan struct{}),
		carrierReady:    make(chan struct{}),
		controlReady:    make(chan struct{}),
		controlVerifier: controlVerifier,
	}
	if cfg.PolicyState != "" {
		// Seed the managed marker before the first registration so a policy
		// removed while the agent was down is recognized and overwritten,
		// instead of leaving a stale managed file beside the host.
		// A state that cannot be restored stays untouched (fail closed) and
		// every policy update retries the restore; networking still starts.
		if err := h.restorePolicyState(); err != nil {
			h.log.Error("cannot restore device/control policy state; keeping the existing files and retrying on each update",
				"path", cfg.PolicyState, "error", err)
		}
	}
	reg, err := h.registerWithFailover(ctx)
	if err != nil {
		conn.Close()
		if localOut != nil {
			localOut.Close()
		}
		cancel()
		return nil, fmt.Errorf("register: %w", err)
	}
	if err := h.checkRegistration(reg); err != nil {
		conn.Close()
		if localOut != nil {
			localOut.Close()
		}
		cancel()
		return nil, err
	}
	// A policy failure is logged by applyRegistration and retried by the next
	// renewal; it never stops the agent.
	_ = h.applyRegistration(reg)
	h.migratedFrom = reg.MigratedFrom

	if cfg.UPnP && cfg.Proxy == nil {
		mapCtx, mapCancel := context.WithTimeout(ctx, 5*time.Second)
		mapper, mapErr := upnp.Map(mapCtx, conn.LocalAddr().(*net.UDPAddr).Port, "chast host "+cfg.ID)
		mapCancel()
		if mapErr != nil {
			h.log.Warn("UPnP mapping unavailable", "error", mapErr)
		} else {
			h.upnpPort = mapper.ExternalPort()
			h.log.Info("UPnP port mapped", "external_port", h.upnpPort,
				"internal_port", conn.LocalAddr().(*net.UDPAddr).Port,
				"gateway", mapper.Gateway().ControlURL)
			go renewUPnP(ctx, h.log, mapper)
		}
	}

	go h.readLoop()
	if h.localOut != nil {
		go h.localLoop()
	}
	go h.keepaliveLoop()
	go h.rendezvousControlLoop()
	go h.relayHelloLoop()
	go h.refreshLoop()
	go h.hostEventLoop()
	if cfg.PolicyState != "" {
		go h.clientStrategyLoop()
	}
	if cfg.LiveState != "" {
		go h.liveConnectionsLoop()
	}
	if h.carrier != nil {
		go h.carrierLinkLoop()
	}
	if cfg.AuditSpool != "" {
		go h.auditSpoolLoop(cfg.AuditSpool)
	}
	if cfg.ControlRoleReceiptSpool != "" {
		go h.controlRoleReceiptSpoolLoop(cfg.ControlRoleReceiptSpool)
	}
	if cfg.UploadRecordings {
		go h.hostRecordingUploadLoop(cfg.RecordingQueue)
	}

	h.log.Info("host agent listening", "on", conn.LocalAddr().String(), "forwarding_to", local.String(), "relay", reg.Relay)
	h.reportInfo()
	return h, nil
}

// localForwardConn opens a second datagram socket when the punch socket is
// bound to one address family and the local control address uses the other:
// a socket bound to ::1 cannot write to 127.0.0.1. A wildcard IPv6 bind is
// treated as dual-stack, which the supported platforms provide by default.
func localForwardConn(conn *net.UDPConn, local *net.UDPAddr) (*net.UDPConn, error) {
	bind, ok := conn.LocalAddr().(*net.UDPAddr)
	if !ok || local == nil || local.IP == nil {
		return nil, nil
	}
	connV4 := bind.IP.To4() != nil
	localV4 := local.IP.To4() != nil
	if connV4 == localV4 || (!connV4 && bind.IP.IsUnspecified()) {
		return nil, nil
	}
	network := "udp4"
	if !localV4 {
		network = "udp6"
	}
	return net.ListenUDP(network, nil)
}

func (h *HostAgent) LocalAddr() net.Addr { return h.conn.LocalAddr() }

// Info returns a snapshot of the registration and the last viewer path. Safe
// to call while the agent is running.
func (h *HostAgent) Info() HostInfo {
	h.mu.Lock()
	defer h.mu.Unlock()
	return h.infoLocked()
}

func (h *HostAgent) infoLocked() HostInfo {
	viewer := addrValue(h.viewer)
	path := h.viewerPath
	transport := h.viewerTransport
	if h.tcpViewer != "" {
		viewer = h.tcpViewer
		path = "direct"
		transport = "tcp"
	}
	return HostInfo{
		ID:           h.cfg.ID,
		Listen:       h.conn.LocalAddr().String(),
		Punch:        addrValue(h.punch),
		Relay:        addrValue(h.relay),
		Viewer:       viewer,
		Path:         path,
		Transport:    transport,
		NAT:          h.natType,
		UPnPPort:     h.upnpPort,
		MigratedFrom: h.migratedFrom,
		Policy:       h.policy,
	}
}

func (h *HostAgent) reportInfo() {
	h.mu.Lock()
	info := h.infoLocked()
	policyKey := ""
	if info.Policy != nil {
		policyKey = fmt.Sprintf("%s:%d:%d", info.Policy.Mode, info.Policy.PolicyVersion, info.Policy.PermissionCeiling)
	}
	key := info.Relay + "|" + info.Viewer + "|" + info.Path + "|" + info.Transport + "|" +
		info.NAT + "|" + info.MigratedFrom + "|" + policyKey
	changed := key != h.lastInfo
	h.lastInfo = key
	h.mu.Unlock()
	if changed && h.cfg.OnInfo != nil {
		h.cfg.OnInfo(info)
	}
}

func (h *HostAgent) Close() {
	h.routes.close()
	h.cancel()
	h.mu.Lock()
	if h.controlConn != nil {
		h.controlConn.Close()
	}
	for conn := range h.tcpLinks {
		conn.Close()
	}
	h.mu.Unlock()
	h.conn.Close()
	if h.localOut != nil {
		h.localOut.Close()
	}
}

// WaitReady waits for the first keepalive acknowledgement, which is what makes
// the host's observed address usable for punching. An authenticated shared
// carrier or rendezvous control link is accepted instead when UDP cannot
// leave its network. The relay acknowledgement is waited for briefly but
// is not required: a direct-only deployment may not have a relay.
func (h *HostAgent) WaitReady(ctx context.Context) error {
	viaCarrier := false
	select {
	case <-h.keepaliveReady:
	case <-h.carrierReady:
		viaCarrier = true
		h.log.Warn("keepalive has not answered; continuing on the carrier link")
	case <-h.controlReady:
		// Prefer the UDP registration when both are starting together: its
		// acknowledgement also records direct candidates and relay readiness.
		select {
		case <-h.keepaliveReady:
		case <-h.carrierReady:
			return nil
		case <-time.After(300 * time.Millisecond):
			return nil
		case <-ctx.Done():
			return ctx.Err()
		}
	case <-ctx.Done():
		return ctx.Err()
	}
	if viaCarrier {
		return nil
	}
	select {
	case <-h.relayReady:
	case <-ctx.Done():
		return ctx.Err()
	case <-time.After(2 * time.Second):
		h.log.Warn("relay did not acknowledge yet; direct connections can still work")
	}
	return nil
}

// registerWithFailover tries every endpoint once. A server that answers with
// an application error still causes a rotation, so a single broken node cannot
// keep the host offline while a healthy one is known.
func (h *HostAgent) registerWithFailover(ctx context.Context) (registerResult, error) {
	var lastErr error
	for attempt := 0; attempt < h.servers.Len(); attempt++ {
		attemptCtx, cancel := context.WithTimeout(ctx, 10*time.Second)
		reg, err := h.api.register(attemptCtx, h.cfg.ID, h.cfg.OldID, h.priv, h.cfg.Fingerprint,
			h.cfg.WakeRelay, h.wakeTargets())
		cancel()
		if err == nil {
			return reg, nil
		}
		lastErr = err
		if next, ok := h.servers.Next(); ok {
			h.api.setBase(next)
			h.log.Warn("registration failed; trying the next rendezvous server", "server", next, "error", err)
		}
	}
	if lastErr == nil {
		lastErr = errors.New("no rendezvous server answered")
	}
	return registerResult{}, lastErr
}

func (h *HostAgent) rotateServer(reason string) {
	if next, ok := h.servers.Next(); ok {
		h.api.setBase(next)
		h.log.Warn("switching rendezvous server", "server", next, "reason", reason)
	}
}

// checkRegistration verifies the server's answer when the operator pinned the
// server public key. Without a pin the fields are still checked for internal
// consistency so a confused proxy cannot silently swap the host key.
func (h *HostAgent) checkRegistration(reg registerResult) error {
	if reg.PublicKey != "" && reg.PublicKey != h.publicKey {
		return fmt.Errorf("server registered a different host public key")
	}
	if h.cfg.ServerPublicKey == "" {
		return nil
	}
	if reg.ServerPublicKey != "" && reg.ServerPublicKey != h.cfg.ServerPublicKey {
		return fmt.Errorf("server identity does not match the pinned --server-pubkey")
	}
	binding, err := identity.VerifyHostBinding(reg.Binding, h.cfg.ServerPublicKey)
	if err != nil {
		return fmt.Errorf("verified host binding: %w", err)
	}
	if binding.ID != h.cfg.ID || binding.PublicKey != h.publicKey || binding.Fingerprint != h.cfg.Fingerprint {
		return fmt.Errorf("server signed a binding for a different host identity")
	}
	return nil
}

// applyRegistration always applies the network configuration, wake jobs and
// update notice. The returned error only describes the device/control policy
// part: it is logged here, retried by the next registration and must never be
// treated as a registration failure.
func (h *HostAgent) applyRegistration(reg registerResult) error {
	update, persistErr := h.updatePolicy(reg.DevicePolicy, reg.ControlPolicy, true)
	policyErr := persistErr
	if persistErr != nil {
		policyErr = fmt.Errorf("device policy was not persisted: %w", persistErr)
	} else if update.controlErr != nil {
		policyErr = fmt.Errorf("control policy was not applied; kept the known role state: %w", update.controlErr)
	}
	h.notePolicyError(policyErr, update.controlErr)
	policy, policyChanged, roleChanged := update.policy, update.changed, update.roleChanged
	controlTrusted := h.controlTrusted()
	if reg.ConfigSerial > 0 && len(reg.RendezvousServers) > 0 {
		if h.servers.Apply(reg.ConfigSerial, reg.RendezvousServers) {
			h.log.Info("rendezvous configuration updated",
				"serial", reg.ConfigSerial, "servers", h.servers.List())
		}
	}
	punch, err := resolveUDP(reg.Punch)
	if err != nil {
		h.log.Warn("registration returned an unusable punch address", "punch", reg.Punch, "error", err)
	}
	punch6, err := resolveUDP(reg.PunchV6)
	if err != nil {
		h.log.Warn("registration returned an unusable IPv6 punch address", "punch_v6", reg.PunchV6, "error", err)
	}
	tcpPunch := resolveTCP(reg.TCPPunch)
	relay, err := resolveUDP(reg.Relay)
	if err != nil {
		h.log.Warn("registration returned an unusable relay address", "relay", reg.Relay, "error", err)
	}
	endpoints := reg.Relays
	if len(endpoints) == 0 && reg.Relay != "" {
		endpoints = []string{reg.Relay}
	}
	relaySet := resolveUDPAll(endpoints)
	h.mu.Lock()
	h.controlEventsV2 = reg.ControlEventsVersion == 2 && controlTrusted
	if punch != nil {
		h.punch = punch
	}
	if punch6 != nil && familyAllowed(h.conn.LocalAddr().(*net.UDPAddr).IP, punch6.IP) {
		if !sameAddr(h.punch6, punch6) {
			h.log.Info("IPv6 rendezvous endpoint updated", "punch_v6", punch6.String())
		}
		h.punch6 = punch6
	}
	if tcpPunch != nil && (h.tcpPunch == nil || h.tcpPunch.String() != tcpPunch.String()) {
		h.tcpPunch = tcpPunch
		h.log.Info("TCP punch endpoint updated", "tcp_punch", tcpPunch.String())
	}
	if relay != nil && !sameAddr(h.relay, relay) {
		h.relay = relay
		h.log.Info("relay address updated", "relay", relay.String())
	}
	if len(relaySet) > 0 {
		if relay != nil && !containsUDPAddr(relaySet, relay) {
			relaySet = append(relaySet, cloneAddr(relay))
		}
		if !sameUDPAddrSet(h.relaySet, relaySet) {
			h.log.Info("relay challenge set updated", "endpoints", addrList(relaySet))
		}
		h.relaySet = relaySet
	}
	if reg.ExpiresInSec > 0 {
		refresh := time.Duration(reg.ExpiresInSec) * time.Second / 2
		if refresh < 5*time.Second {
			refresh = 5 * time.Second
		}
		h.refresh = refresh
	}
	if reg.Carrier != h.sharedCarrier || reg.CarrierV6 != h.sharedCarrierV6 {
		h.sharedCarrier = reg.Carrier
		h.sharedCarrierV6 = reg.CarrierV6
		h.log.Info("carrier endpoint updated", "carrier", reg.Carrier, "carrier_v6", reg.CarrierV6)
	}
	h.sharedCarrierToken = reg.CarrierToken
	h.controlServerKey = reg.ServerPublicKey
	var notice *softwareInfo
	if reg.Software.updateAvailable() {
		if h.softwareSeen != reg.Software.Version {
			h.softwareSeen = reg.Software.Version
			offer := *reg.Software
			notice = &offer
		}
	} else {
		h.softwareSeen = ""
	}
	h.mu.Unlock()
	if persistErr == nil {
		h.applyRegistrationPolicy(policy, policyChanged, roleChanged)
	}
	h.relayWakeJobs(reg.Wake)
	if notice != nil {
		h.log.Info("software update available",
			"version", notice.Version, "current", Version, "url", notice.URL)
		h.startUpdate(*notice)
	}
	h.reportInfo()
	return policyErr
}

// notePolicyError logs a policy failure once per distinct message. A control
// policy received while no pins are configured is expected on unmanaged role
// setups and is only reported at info level.
func (h *HostAgent) notePolicyError(err, controlErr error) {
	text := ""
	if err != nil {
		text = err.Error()
	}
	h.mu.Lock()
	repeated := text == h.policyErrLogged
	h.policyErrLogged = text
	h.mu.Unlock()
	switch {
	case err == nil:
		if !repeated {
			h.log.Info("registration policy applied again")
		}
	case repeated:
		h.log.Debug("registration policy still not applied", "error", err)
	case errors.Is(controlErr, errControlTrustUnset):
		h.log.Info("server sent a control policy but no access pins are configured; the native host keeps enforcing roles itself", "error", err)
	default:
		h.log.Warn("registration policy was not applied; network configuration was", "error", err)
	}
}

func (h *HostAgent) applyRegistrationPolicy(policy *DevicePolicy, policyChanged, roleChanged bool) {
	if roleChanged && h.cfg.OnRevoke != nil {
		h.cfg.OnRevoke(RevokeEvent{Kind: "control_policy", Policy: cloneDevicePolicy(policy)})
	}
	if policyChanged {
		if policy == nil {
			h.log.Info("device is unmanaged; local authentication remains in effect")
		} else {
			h.log.Info("device policy received", "mode", policy.Mode,
				"version", policy.PolicyVersion, "permission_ceiling", policy.PermissionCeiling)
			if !policy.Valid() {
				h.log.Warn("unknown device policy mode; the host must keep this device managed",
					"mode", policy.Mode, "version", policy.PolicyVersion)
			}
		}
	}
	if policy == nil {
		h.mu.Lock()
		h.receiptVersion = 0
		h.receiptTried = 0
		h.mu.Unlock()
	} else {
		h.maybeReportPolicyReceipt(policy)
	}
}

// maybeReportPolicyReceipt reports a policy version after the host confirmed
// it in the shared acknowledgement file. The POST runs off the read loop: a
// slow management API must never stall keepalives. A missing or stale
// acknowledgement leaves the receipt unsent and a later registration retries.
func (h *HostAgent) maybeReportPolicyReceipt(policy *DevicePolicy) {
	if policy == nil || h.cfg.PolicyAck == "" {
		return
	}
	h.mu.Lock()
	if h.receiptVersion == policy.PolicyVersion || h.receiptTried == policy.PolicyVersion {
		h.mu.Unlock()
		return
	}
	ackPath := h.cfg.PolicyAck
	h.mu.Unlock()
	ack, ok := readPolicyAck(ackPath)
	if !ok || !ack.confirms(policy) {
		return
	}
	h.mu.Lock()
	h.receiptTried = policy.PolicyVersion
	h.mu.Unlock()
	detail := ack.Detail
	if detail == "" {
		detail = "host applied policy version " +
			strconv.FormatUint(uint64(policy.PolicyVersion), 10)
	}
	version := policy.PolicyVersion
	applied := ack.Applied
	go func() {
		timestamp := time.Now().Unix()
		req := policyReceiptRequest{
			PolicyVersion: version,
			Applied:       applied,
			Detail:        detail,
			Timestamp:     timestamp,
			Signature: identity.Sign(h.priv, identity.HostDevicePolicyReceiptMessage(
				h.cfg.ID, version, applied, detail, timestamp)),
		}
		ctx, cancel := context.WithTimeout(h.ctx, 10*time.Second)
		defer cancel()
		if err := h.api.reportDevicePolicyReceipt(ctx, h.cfg.ID, req); err != nil {
			h.log.Warn("cannot report device policy receipt", "version", version, "error", err)
			h.mu.Lock()
			if h.receiptTried == version {
				h.receiptTried = 0
			}
			h.mu.Unlock()
			return
		}
		h.mu.Lock()
		if h.policy != nil && h.policy.PolicyVersion == version {
			h.receiptVersion = version
		}
		h.mu.Unlock()
		h.log.Info("device policy receipt accepted", "version", version, "applied", applied)
	}()
}

// startUpdate stages the advertised release at most once per version. The
// download runs off the read loop: a slow or capped link must never stall
// keepalives. Verification happens before anything is written, and the
// installer only runs after the digest matches.
func (h *HostAgent) startUpdate(n softwareInfo) {
	if !h.cfg.AutoUpdate {
		return
	}
	h.mu.Lock()
	if h.updatesTried[n.Version] {
		h.mu.Unlock()
		return
	}
	if h.updatesTried == nil {
		h.updatesTried = make(map[string]bool)
	}
	h.updatesTried[n.Version] = true
	h.mu.Unlock()

	notice := updater.Notice{
		Version:            n.Version,
		URL:                n.URL,
		SHA256:             n.SHA256,
		Size:               n.Size,
		Signature:          n.Signature,
		PublisherKeyID:     n.PublisherKeyID,
		PublisherSignature: n.PublisherSignature,
	}
	go h.runUpdate(notice)
}

// runUpdate verifies the notice, stages the installer with its signed
// sidecars, and only then hands the staged path to the launcher.
func (h *HostAgent) runUpdate(notice updater.Notice) {
	if err := updater.Verify(notice, h.cfg.ServerPublicKey); err != nil {
		h.log.Error("software update rejected", "version", notice.Version, "error", err)
		return
	}
	if len(h.cfg.PublisherPublicKeys) != 0 {
		if err := updater.VerifyPublisher(notice, h.cfg.PublisherPublicKeys...); err != nil {
			h.log.Error("software update publisher rejected", "version", notice.Version, "error", err)
			return
		}
	}
	client := &http.Client{Timeout: 15 * time.Minute}
	if h.cfg.TLS != nil || h.cfg.Proxy != nil {
		client.Transport = h.cfg.Proxy.HTTPTransport(h.cfg.TLS)
	}
	ctx, cancel := context.WithTimeout(h.ctx, 15*time.Minute)
	defer cancel()
	path, err := stageVerifiedInstaller(ctx, client, notice, h.cfg.UpdateDir,
		h.cfg.PublisherPublicKeys)
	if err != nil {
		switch {
		case errors.Is(err, errUpdateDownload):
			h.log.Error("software update download failed", "version", notice.Version, "error", err)
		case errors.Is(err, errUpdateDigest):
			h.log.Error("software update staged file no longer matches", "version", notice.Version,
				"error", err)
		default:
			h.log.Error("software update rejected", "version", notice.Version, "error", err)
		}
		return
	}
	h.log.Info("software update staged", "version", notice.Version,
		"path", path, "size", notice.Size, "sha256", notice.SHA256)
	if len(h.cfg.PublisherPublicKeys) == 0 {
		h.log.Warn("software update has no pinned publisher key; the installer will verify its own embedded key",
			"version", notice.Version, "path", path)
	}
	launch := h.launchUpdate
	if launch == nil {
		launch = updater.Launch
	}
	if err := launch(path); err != nil {
		h.log.Error("software update launch failed", "version", notice.Version,
			"path", path, "error", err)
		return
	}
	h.log.Info("software update installer started", "version", notice.Version, "path", path)
}

var (
	errUpdateDownload = errors.New("download")
	errUpdateDigest   = errors.New("staged file no longer matches")
)

// stageVerifiedInstaller downloads a release and the detached publisher
// metadata that must sit beside a single-file installer, re-checks the
// advertised digest, and verifies the manifest when a publisher key is
// pinned. A path returned here is the only installer the caller may launch.
func stageVerifiedInstaller(ctx context.Context, client *http.Client, notice updater.Notice,
	dir string, publisherKeys []string) (string, error) {
	path, err := updater.Fetch(ctx, client, notice, dir)
	if err != nil {
		return "", fmt.Errorf("%w: %v", errUpdateDownload, err)
	}
	if err := updater.VerifyFile(path, notice.SHA256, notice.Size); err != nil {
		return "", fmt.Errorf("%w: %v", errUpdateDigest, err)
	}
	manifestPath, signaturePath, err := updater.FetchInstallerSidecars(
		ctx, client, notice.URL, path)
	if err != nil {
		return "", fmt.Errorf("release metadata: %w", err)
	}
	if len(publisherKeys) == 0 {
		// The packaged installer still refuses to install without its own
		// embedded publisher key, so an unsigned development layout stays
		// fail-closed even when the agent has no pinned key.
		return path, nil
	}
	if _, err := updater.VerifyInstallerRelease(path, manifestPath, signaturePath,
		publisherKeys...); err != nil {
		return "", fmt.Errorf("installer signature: %w", err)
	}
	return path, nil
}

// relayWakeJobs broadcasts queued Wake-on-LAN jobs on the target's link. The
// server already scopes delivery to relay agents whose reported link matches
// the target's, but the agent re-checks against its current interfaces so a
// delivery queued before a DHCP change is dropped instead of leaking a packet
// onto a different LAN. An explicit --wake-targets override is used as-is for
// diagnostics. The server repeats an unexpired job because it cannot know if a
// registration response arrived; wakeSeen suppresses it only after a successful
// send, leaving local failures eligible for the next registration refresh.
func (h *HostAgent) relayWakeJobs(jobs []wake.Job) {
	if !h.cfg.WakeRelay || len(jobs) == 0 {
		return
	}
	override := len(h.cfg.WakeTargets) > 0
	local := h.wakeTargets()
	for _, job := range jobs {
		targets := local
		if !override {
			targets = sharedTargets(job.Broadcasts, local)
		}
		if len(targets) == 0 {
			h.log.Warn("wake relay skipped: no link shared with the target",
				"target", job.Target, "job", job.ID)
			continue
		}
		h.mu.Lock()
		seen := h.wakeSeen[job.ID]
		h.mu.Unlock()
		if seen {
			continue
		}
		sent, err := wol.SendTo(job.MAC, targets)
		if err != nil {
			h.log.Warn("wake relay failed", "target", job.Target, "mac", job.MAC, "error", err)
			continue
		}
		h.mu.Lock()
		if h.wakeSeen == nil || len(h.wakeSeen) >= 512 {
			h.wakeSeen = make(map[string]bool)
		}
		h.wakeSeen[job.ID] = true
		h.mu.Unlock()
		h.log.Info("wake relayed", "target", job.Target, "mac", job.MAC,
			"packets", sent, "job", job.ID)
	}
}

// wakeTargets reports the directed broadcast endpoints this agent can reach.
// An explicit override wins; otherwise every up, non-loopback IPv4 interface
// contributes its directed broadcast. The limited broadcast is never reported
// because every host would report the same value, so it cannot identify a
// link.
func (h *HostAgent) wakeTargets() []string {
	if len(h.cfg.WakeTargets) > 0 {
		return wol.NormalizeTargets(h.cfg.WakeTargets)
	}
	return append([]string{}, wol.DirectedTargets(wol.Port)...)
}

// sharedTargets returns the endpoints present in both lists, preserving order
// and duplicates from a. An empty result means the job must not be sent.
func sharedTargets(a, b []string) []string {
	if len(a) == 0 || len(b) == 0 {
		return nil
	}
	set := make(map[string]struct{}, len(b))
	for _, value := range b {
		set[value] = struct{}{}
	}
	var out []string
	for _, value := range a {
		if _, ok := set[value]; ok {
			out = append(out, value)
		}
	}
	return out
}

func (h *HostAgent) getPunch() *net.UDPAddr {
	h.mu.Lock()
	defer h.mu.Unlock()
	return cloneAddr(h.punch)
}

func (h *HostAgent) getPunch6() *net.UDPAddr {
	h.mu.Lock()
	defer h.mu.Unlock()
	return cloneAddr(h.punch6)
}

func (h *HostAgent) getRelay() *net.UDPAddr {
	h.mu.Lock()
	defer h.mu.Unlock()
	return cloneAddr(h.relay)
}

// relayEndpoints lists every advertised relay address plus the primary one.
// A host may receive a challenge from any of them because they all reach the
// same relay instance on the lease's port.
func (h *HostAgent) relayEndpoints() []*net.UDPAddr {
	h.mu.Lock()
	defer h.mu.Unlock()
	return h.relayEndpointsLocked()
}

func (h *HostAgent) relayEndpointsLocked() []*net.UDPAddr {
	out := make([]*net.UDPAddr, 0, len(h.relaySet)+1)
	for _, addr := range h.relaySet {
		out = append(out, cloneAddr(addr))
	}
	if h.relay != nil && !containsUDPAddr(out, h.relay) {
		out = append(out, cloneAddr(h.relay))
	}
	return out
}

func (h *HostAgent) relayAllowed(src *net.UDPAddr) bool {
	for _, addr := range h.relayEndpoints() {
		if sameAddr(src, addr) {
			return true
		}
	}
	return false
}

// acceptsControl admits control datagrams from either rendezvous address or a
// relay endpoint. A dual-stack host keeps an IPv4 and an IPv6 mapping alive, so
// dropping the IPv6 source would leave that mapping unverified.
func (h *HostAgent) acceptsControl(src, punch, punch6 *net.UDPAddr) bool {
	return sameAddr(src, punch) || sameAddr(src, punch6) || h.relayAllowed(src)
}

// acceptViewerSourceLocked reports whether data from src may become the
// forwarding target. A live local route, a relay endpoint and a recently
// punched viewer address qualify. Each admitted viewer keeps its own route;
// the most recently received viewer must not revoke the others after punch TTL.
func (h *HostAgent) acceptViewerSourceLocked(src *net.UDPAddr) bool {
	if h.routes.contains(src.String()) {
		return true
	}
	for _, relay := range h.relayEndpointsLocked() {
		if sameAddr(src, relay) {
			return true
		}
	}
	key := src.String()
	expiry, ok := h.punchPeers[key]
	if !ok {
		return false
	}
	if time.Now().After(expiry) {
		delete(h.punchPeers, key)
		return false
	}
	return true
}

// rememberPunchPeer records a viewer address the rendezvous service vouched
// for, with a short expiry.
func (h *HostAgent) rememberPunchPeer(addr *net.UDPAddr) {
	if addr == nil {
		return
	}
	h.mu.Lock()
	defer h.mu.Unlock()
	if h.punchPeers == nil {
		h.punchPeers = make(map[string]time.Time)
	}
	if len(h.punchPeers) >= 64 {
		now := time.Now()
		for key, expiry := range h.punchPeers {
			if now.After(expiry) {
				delete(h.punchPeers, key)
			}
		}
		if len(h.punchPeers) >= 64 {
			return
		}
	}
	h.punchPeers[addr.String()] = time.Now().Add(punchTargetTTL)
}

func (h *HostAgent) getNATType() string {
	h.mu.Lock()
	defer h.mu.Unlock()
	return h.natType
}

// noteObserved records the public mapping each server port sees. Both probes
// come from the same socket, so a cone NAT keeps the port stable while a
// symmetric NAT allocates a different one per destination.
func (h *HostAgent) noteObserved(primary bool, candidate string) {
	if candidate == "" {
		return
	}
	addr, err := resolveUDP(candidate)
	if err != nil || addr == nil {
		return
	}
	h.mu.Lock()
	if primary {
		h.observedPunch = addr
	} else {
		h.observedRelay = addr
	}
	nat := classifyNAT(h.observedPunch, h.observedRelay)
	changed := nat != "" && nat != h.natType
	if changed {
		h.natType = nat
	}
	h.mu.Unlock()
	if changed {
		h.log.Info("NAT type detected", "nat", nat)
		h.sendKeepalive()
		h.reportInfo()
	}
}

func (h *HostAgent) readLoop() {
	buf := make([]byte, 65535)
	for {
		n, src, err := h.conn.ReadFromUDP(buf)
		if err != nil {
			if h.ctx.Err() == nil {
				h.log.Error("host agent read", "error", err)
			}
			return
		}
		if n == 0 {
			continue
		}
		data := buf[:n]
		h.mu.Lock()
		punch := cloneAddr(h.punch)
		punch6 := cloneAddr(h.punch6)
		h.mu.Unlock()

		if wire.IsControl(data) {
			msg, decodeErr := wire.Decode(data)
			switch {
			case decodeErr == nil && msg.Type == wire.TypePunchProbe:
				h.handlePunchProbe(msg, src)
			case h.acceptsControl(src, punch, punch6):
				h.handleControl(data, src)
			}

			// A punch from a viewer is only a NAT probe; there is nothing to
			// forward. The host's own punch was sent when the server notified it.
			continue
		}
		if sameAddr(src, h.local) {
			h.mu.Lock()
			remote := cloneAddr(h.remote)
			h.mu.Unlock()
			if remote == nil {
				continue
			}
			h.conn.WriteToUDP(data, remote)
			continue
		}
		h.mu.Lock()
		accepted := h.acceptViewerSourceLocked(src)
		if accepted {
			h.remote = cloneAddr(src)
		}
		h.mu.Unlock()
		if !accepted {
			// Not the punched viewer and not the relay: forwarding replies
			// here would let one datagram redirect the whole session.
			continue
		}
		h.noteViewer(src)
		h.confirmPunchPeer(src.String())
		route := src.String()
		id, payload, multiplex := carrier.DecodeMux(data)
		if multiplex {
			if !h.relayAllowed(src) {
				continue
			}
			route += "/" + strconv.FormatUint(id, 10)
			data = payload
		}
		peer := cloneAddr(src)
		_ = h.routes.forward(route, h.local, data, func(reply []byte) error {
			if multiplex {
				reply = carrier.EncodeMux(id, reply)
			}
			if len(reply) == 0 {
				return nil
			}
			_, err := h.conn.WriteToUDP(reply, peer)
			return err
		})
	}
}

// localLoop carries replies from local control addresses that cannot be
// reached from the punch socket's address family; the punch socket still
// carries them to the viewer.
func (h *HostAgent) localLoop() {
	buf := make([]byte, 65535)
	for {
		n, src, err := h.localOut.ReadFromUDP(buf)
		if err != nil {
			if h.ctx.Err() == nil {
				h.log.Error("host agent local read", "error", err)
			}
			return
		}
		if n == 0 || !sameAddr(src, h.local) {
			continue
		}
		h.mu.Lock()
		remote := cloneAddr(h.remote)
		h.mu.Unlock()
		if remote == nil {
			continue
		}
		h.conn.WriteToUDP(buf[:n], remote)
	}
}

// noteViewer records a new viewer path and reports a change. A relayed viewer
// is seen by this agent as one of the relay endpoints, while a direct viewer
// keeps its own public address.
func (h *HostAgent) noteViewer(src *net.UDPAddr) {
	path := "direct"
	for _, relay := range h.relayEndpoints() {
		if sameAddr(src, relay) {
			path = "relay"
			break
		}
	}
	h.mu.Lock()
	if h.tcpViewer != "" {
		// A live punched link is the reported path: the UDP datagram seen here
		// is the relay or a stale punch, not what the local client receives.
		h.mu.Unlock()
		return
	}
	first := h.viewer == nil
	changed := !sameAddr(h.viewer, src) || h.viewerPath != path
	if changed {
		h.viewer = cloneAddr(src)
		h.viewerPath = path
	}
	h.viewerTransport = "udp"
	h.mu.Unlock()
	if !changed {
		return
	}
	if first {
		h.log.Info("viewer path established", "from", src.String(), "path", path)
	} else {
		h.log.Info("viewer path switched", "from", src.String(), "path", path)
	}
	h.reportInfo()
}

func (h *HostAgent) handleControl(data []byte, src *net.UDPAddr) {
	msg, err := wire.Decode(data)
	if err != nil {
		return
	}
	fromPunch := sameAddr(src, h.getPunch()) || sameAddr(src, h.getPunch6())
	fromRelay := h.relayAllowed(src)
	switch msg.Type {
	case wire.TypeKeepaliveChallenge:
		if !fromPunch ||
			msg.HostID != h.cfg.ID || (msg.Candidate == "" && msg.CandidateV6 == "") || msg.Nonce == "" {
			h.log.Debug("ignoring keepalive challenge", "from", src.String(), "host", msg.HostID,
				"candidate", msg.Candidate, "candidate_v6", msg.CandidateV6)
			return
		}
		candidate := msg.Candidate
		if candidate == "" {
			candidate = msg.CandidateV6
		}
		signature := identity.Sign(h.priv, identity.KeepaliveMessage(h.cfg.ID, candidate, msg.Nonce))
		h.conn.WriteToUDP(wire.Encode(wire.Message{
			Type:         wire.TypeKeepaliveAuth,
			HostID:       h.cfg.ID,
			Nonce:        msg.Nonce,
			Candidate:    msg.Candidate,
			CandidateV6:  msg.CandidateV6,
			Signature:    signature,
			LocalAddrs:   h.localAddrs,
			LocalAddrsV6: h.localAddrsV6,
			NATType:      h.getNATType(),
			UpnpPort:     h.upnpPort,
			SelfV6:       h.selfV6,
		}), src)
	case wire.TypeKeepaliveAck:
		if !fromPunch {
			return
		}
		if !msg.OK {
			h.log.Warn("keepalive refused", "error", msg.Error)
			return
		}
		if msg.Candidate != "" {
			h.noteObserved(true, msg.Candidate)
		}
		h.keepaliveOnce.Do(func() { close(h.keepaliveReady) })
	case wire.TypePunchPeer:
		if !fromPunch || h.cfg.Proxy != nil {
			return
		}
		if msg.WantLocalAddrs {
			h.answerLocalAddr(msg.Nonce, src)
		}
		conn := h.conn.LocalAddr().(*net.UDPAddr)
		connIP := conn.IP
		var v4Peer, v6Peer *net.UDPAddr
		if addr, err := resolveUDP(msg.Candidate); err == nil && addr != nil &&
			familyAllowed(connIP, addr.IP) {
			v4Peer = addr
		}
		if addr, err := resolveUDP(msg.CandidateV6); err == nil && addr != nil &&
			familyAllowed(connIP, addr.IP) {
			v6Peer = addr
		}
		// The rendezvous service includes these only when it observed this host
		// and the viewer behind the same public address. A LAN path never
		// traverses the NAT, so a symmetric mapping that makes the public v4
		// punch hopeless does not apply; RustDesk's intranet path is likewise
		// taken independently of its relay_v4 decision.
		locals := mergeCandidates(conn, msg.LocalAddrs, msg.LocalAddrsV6)
		if v4Peer == nil && v6Peer == nil && len(locals) == 0 {
			return
		}
		// A symmetric NAT on either side allocates a new public port per
		// destination, so punching the observed v4 candidate cannot complete.
		// Skip only v4 and let the viewer fall back to the relay for it. IPv6
		// does not traverse the NAT, so it is punched in parallel regardless,
		// exactly like RustDesk's punch_v6, which starts before the v4 relay
		// branch.
		h.mu.Lock()
		symmetric := h.natType == NATSymmetric
		h.mu.Unlock()
		// When the v4 punch is hopeless and no other family or local path can
		// carry the session, tell the viewer now. RustDesk's host makes the
		// same call by answering with a relay it created, so the viewer does
		// not spend its remaining window probing a hole that cannot open.
		if (symmetric || msg.NATType == NATSymmetric) && v4Peer != nil && v6Peer == nil && len(locals) == 0 {
			h.sendRelayHint(msg.Nonce)
		}
		if v4Peer != nil {
			h.rememberPunchPeer(v4Peer)
			if symmetric || msg.NATType == NATSymmetric {
				h.log.Info("symmetric NAT; skipping the v4 punch", "candidate", v4Peer.String())
			} else {
				h.log.Info("punch request from viewer", "candidate", v4Peer.String())
				go h.sendPunches(v4Peer, msg.Nonce)
			}
			// The viewer's gateway mapping stays reachable even when its
			// observed source port differs per destination (symmetric NAT).
			if mapped, err := resolveUDP(candidateWithUpnpPort(msg.Candidate, msg.UpnpPort)); err == nil &&
				mapped != nil && !sameAddr(mapped, v4Peer) && familyAllowed(connIP, mapped.IP) {
				h.rememberPunchPeer(mapped)
				h.log.Info("punching the viewer's UPnP mapping", "candidate", mapped.String())
				go h.sendPunches(mapped, msg.Nonce)
			}
		}
		if v6Peer != nil {
			h.rememberPunchPeer(v6Peer)
			h.log.Info("punching the viewer over IPv6", "candidate", v6Peer.String())
			go h.sendPunches(v6Peer, msg.Nonce)
		}
		for _, peer := range locals {
			if sameAddr(peer, v4Peer) || sameAddr(peer, v6Peer) {
				continue
			}
			h.rememberPunchPeer(peer)
			h.log.Info("punching the viewer on the local network", "candidate", peer.String())
			go h.sendPunches(peer, msg.Nonce)
		}
	case wire.TypeTCPPunch:
		if !fromPunch || msg.HostID != h.cfg.ID || len(msg.Nonce) < 8 || len(msg.Nonce) > 64 {
			return
		}
		h.log.Debug("TCP punch trigger received", "nonce", msg.Nonce)
		h.startTCPPunch(msg.Nonce, msg.Candidate, msg.NATType, msg.IsLocal)
	case wire.TypeRelayChallenge:
		if !fromRelay || msg.HostID != h.cfg.ID ||
			msg.Candidate == "" || msg.Nonce == "" {
			return
		}
		candidate := msg.Candidate
		if msg.Multiplex {
			candidate += "\nMUX1"
		}
		signature := identity.Sign(h.priv, identity.RelayMessage(h.cfg.ID, src.Port, candidate, msg.Nonce))
		h.noteObserved(false, msg.Candidate)
		h.conn.WriteToUDP(wire.Encode(wire.Message{
			Type:      wire.TypeRelayAuth,
			Multiplex: msg.Multiplex,
			HostID:    h.cfg.ID,
			Nonce:     msg.Nonce,
			Candidate: msg.Candidate,
			Signature: signature,
		}), src)
	case wire.TypeRelayAck:
		if !fromRelay {
			return
		}
		if !msg.OK {
			h.log.Warn("relay refused the host", "error", msg.Error)
			return
		}
		h.relayOnce.Do(func() { close(h.relayReady) })
	}
}

func (h *HostAgent) sendPunches(peer *net.UDPAddr, nonce string) {
	if h.cfg.Proxy != nil {
		return
	}
	// The listener side of RustDesk's punch_udp: probe with a transaction id
	// and stop on the viewer's first real packet, because an acknowledgement
	// only proves our probe survived, not that the peer is ready to talk.
	stop := h.beginPunchSession(peer)
	defer h.endPunchSession(peer.String(), stop)
	probe := wire.Encode(wire.Message{Type: wire.TypePunchProbe, Nonce: nonce, TID: newNonce()})
	deadline := time.Now().Add(punchProbeWindow)
	gap := punchProbeMinGap
	for time.Now().Before(deadline) {
		if _, err := h.conn.WriteToUDP(probe, peer); err != nil {
			return
		}
		select {
		case <-h.ctx.Done():
			return
		case <-stop:
			return
		case <-time.After(gap):
		}
		gap = nextPunchGap(gap)
	}
}

// sendRelayHint tells the rendezvous service that this punch ends on the relay,
// so it can pass the decision to the viewer that is still probing. One message
// per punch is enough; a repeated punch notification carries the same nonce.
func (h *HostAgent) sendRelayHint(nonce string) {
	punch := h.getPunch()
	if punch == nil {
		return
	}
	h.mu.Lock()
	if h.relayHintNonce == nonce {
		h.mu.Unlock()
		return
	}
	h.relayHintNonce = nonce
	h.mu.Unlock()
	msg := wire.Encode(wire.Message{Type: wire.TypeRelayHint, HostID: h.cfg.ID, Nonce: nonce})
	if _, err := h.conn.WriteToUDP(msg, punch); err != nil {
		h.log.Debug("relay hint write failed", "error", err)
	}
}

// answerLocalAddr reports the LAN candidates the punch socket holds now. The
// rendezvous service asks when a viewer on the host's own network is punching,
// because an address change after the last keepalive would otherwise make the
// viewer probe a stale endpoint. The answer is signed over the exact list and
// echoes the punch nonce, so only the request that asked can consume it.
func (h *HostAgent) answerLocalAddr(nonce string, to *net.UDPAddr) {
	v4, v6 := splitByFamily(localCandidates(h.conn.LocalAddr().(*net.UDPAddr)))
	h.localAddrs, h.localAddrsV6 = v4, v6
	addrs := make([]string, 0, len(v4)+len(v6))
	addrs = append(append(addrs, v4...), v6...)
	h.log.Debug("LAN candidates refreshed", "nonce", nonce, "addrs", addrs)
	ts := time.Now().Unix()
	msg := wire.Encode(wire.Message{
		Type:         wire.TypeLocalAddr,
		HostID:       h.cfg.ID,
		Nonce:        nonce,
		Timestamp:    ts,
		LocalAddrs:   v4,
		LocalAddrsV6: v6,
		Signature:    identity.Sign(h.priv, identity.LocalAddrMessage(h.cfg.ID, nonce, addrs, ts)),
	})
	if _, err := h.conn.WriteToUDP(msg, to); err != nil {
		h.log.Debug("LAN candidate answer failed", "error", err)
	}
}

// beginPunchSession starts one probe round; a newer round for the same address
// replaces and stops the old one.
func (h *HostAgent) beginPunchSession(peer *net.UDPAddr) chan struct{} {
	key := peer.String()
	h.mu.Lock()
	if h.punchSessions == nil {
		h.punchSessions = make(map[string]chan struct{})
	}
	if old, ok := h.punchSessions[key]; ok {
		close(old)
	}
	stop := make(chan struct{})
	h.punchSessions[key] = stop
	h.mu.Unlock()
	return stop
}

func (h *HostAgent) endPunchSession(peer string, stop chan struct{}) {
	h.mu.Lock()
	if h.punchSessions[peer] == stop {
		delete(h.punchSessions, peer)
		close(stop)
	}
	h.mu.Unlock()
}

// confirmPunchPeer stops probing once the viewer sends real data, which is
// exactly when RustDesk's listener ends its punch.
func (h *HostAgent) confirmPunchPeer(peer string) {
	h.mu.Lock()
	if stop, ok := h.punchSessions[peer]; ok {
		delete(h.punchSessions, peer)
		close(stop)
	}
	h.mu.Unlock()
}

// handlePunchProbe acknowledges a viewer's probe. The echoed transaction id is
// the proof the viewer waits for before it treats the path as usable; only an
// address the rendezvous service announced may open a path through this host.
func (h *HostAgent) handlePunchProbe(msg wire.Message, src *net.UDPAddr) {
	if len(msg.TID) != punchTIDLen {
		return
	}
	h.mu.Lock()
	allowed := h.acceptViewerSourceLocked(src)
	h.mu.Unlock()
	if !allowed {
		return
	}
	ack := wire.Encode(wire.Message{Type: wire.TypePunchAck, TID: msg.TID})
	h.conn.WriteToUDP(ack, src)
}

func (h *HostAgent) sendKeepalive() {
	punch := h.getPunch()
	if punch == nil {
		return
	}
	msg := wire.Encode(wire.Message{Type: wire.TypeKeepalive, HostID: h.cfg.ID})
	if _, err := h.conn.WriteToUDP(msg, punch); err != nil {
		h.log.Debug("IPv4 keepalive write failed", "punch", punch.String(), "error", err)
	}
	// A second keepalive over IPv6 keeps that mapping alive independently;
	// without it the server can only ever hand out the IPv4 mapping.
	if punch6 := h.getPunch6(); punch6 != nil {
		if _, err := h.conn.WriteToUDP(msg, punch6); err != nil {
			h.log.Debug("IPv6 keepalive write failed", "punch6", punch6.String(), "error", err)
		}
	}
}

func (h *HostAgent) keepaliveLoop() {
	if h.cfg.Proxy != nil {
		return
	}
	ticker := time.NewTicker(h.cfg.Keepalive)
	defer ticker.Stop()
	h.sendKeepalive()
	for {
		select {
		case <-h.ctx.Done():
			return
		case <-ticker.C:
			h.sendKeepalive()
		}
	}
}

func (h *HostAgent) relayHelloLoop() {
	if h.cfg.Proxy != nil {
		return
	}
	ticker := time.NewTicker(10 * time.Second)
	defer ticker.Stop()
	send := func() {
		raw := wire.Encode(wire.Message{Type: wire.TypeRelayHello, HostID: h.cfg.ID, Multiplex: true})
		// Every advertised endpoint is a way into the same lease. A dual-stack
		// host authenticates on each family so a viewer can pick either one.
		for _, relay := range h.relayEndpoints() {
			h.conn.WriteToUDP(raw, relay)
		}
	}
	send()
	for {
		select {
		case <-h.ctx.Done():
			return
		case <-ticker.C:
			send()
		}
	}
}

const (
	carrierDial      = 5 * time.Second
	carrierReadIdle  = 60 * time.Second
	carrierKeepalive = 20 * time.Second
	carrierRetryMax  = 10 * time.Second
	// punchTargetTTL bounds how long a rendezvous-announced viewer address may
	// become the forwarding target. The viewer connects right after the punch,
	// so a longer window would only widen the spoofing window.
	punchTargetTTL = 2 * time.Minute
)

// carrierLinkLoop keeps one authenticated TCP link to the relay so viewers on
// networks that block UDP can still reach this host. It reconnects after any
// failure until the agent closes.
func (h *HostAgent) carrierLinkLoop() {
	backoff := time.Second
	for {
		if h.ctx.Err() != nil {
			return
		}
		targets := h.carrierTargets()
		if len(targets) == 0 {
			if !h.sleep(2 * time.Second) {
				return
			}
			continue
		}
		started := time.Now()
		target := targets[0]
		established := false
		var err error
		for _, candidate := range targets {
			target = candidate
			established, err = h.runCarrierLink(candidate)
			if h.ctx.Err() != nil {
				return
			}
			if err == nil || established {
				break
			}
			h.log.Warn("carrier dial failed", "carrier", candidate, "error", err)
		}
		if err != nil {
			h.log.Warn("carrier link lost", "carrier", target, "error", err)
		}
		if time.Since(started) > 30*time.Second {
			backoff = time.Second
		}
		if !h.sleep(backoff) {
			return
		}
		backoff *= 2
		if backoff > carrierRetryMax {
			backoff = carrierRetryMax
		}
	}
}

// carrierTargets lists the endpoints worth dialing, preferred address family
// first. The server-wide carrier replaces the relay port's own TCP twin; the
// per-host port stays valid for older servers.
func (h *HostAgent) carrierTargets() []string {
	h.mu.Lock()
	defer h.mu.Unlock()
	if h.sharedCarrier != "" || h.sharedCarrierV6 != "" {
		return carrierCandidateOrder(h.sharedCarrier, h.sharedCarrierV6, preferIPv6Outbound())
	}
	if h.relay == nil {
		return nil
	}
	return []string{net.JoinHostPort(h.relay.IP.String(), strconv.Itoa(h.relay.Port))}
}

// carrierTargetActive reports whether target is still among the current
// candidates, so an established link only drops when its endpoint really went
// away rather than when the preferred family changed.
func (h *HostAgent) carrierTargetActive(target string) bool {
	for _, candidate := range h.carrierTargets() {
		if candidate == target {
			return true
		}
	}
	return false
}

func (h *HostAgent) sleep(d time.Duration) bool {
	select {
	case <-h.ctx.Done():
		return false
	case <-time.After(d):
		return true
	}
}

// runCarrierLink dials one carrier endpoint and pumps frames until the link
// closes. The boolean reports whether the handshake completed, so the caller
// only falls back to another endpoint when the dial itself failed.
func (h *HostAgent) runCarrierLink(relayAddr string) (bool, error) {
	local, err := net.DialTimeout("tcp", h.carrier.String(), carrierDial)
	if err != nil {
		return false, fmt.Errorf("local carrier %s: %w", h.carrier, err)
	}
	defer local.Close()
	if _, err := io.WriteString(local, carrier.MagicRaw); err != nil {
		return false, fmt.Errorf("local carrier magic: %w", err)
	}
	localFrames := carrier.NewFrameReader(bufio.NewReader(local))
	localSend := carrier.NewFrameWriter(local)

	dialCtx, dialCancel := context.WithTimeout(h.ctx, carrierDial)
	conn, err := h.cfg.Proxy.DialContext(dialCtx, "tcp", relayAddr)
	dialCancel()
	if err != nil {
		return false, fmt.Errorf("relay carrier %s: %w", relayAddr, err)
	}
	defer conn.Close()
	_ = conn.SetDeadline(time.Now().Add(10 * time.Second))
	hello, err := json.Marshal(carrier.HostHello{HostID: h.cfg.ID, Multiplex: true})
	if err != nil {
		return false, err
	}
	if _, err := io.WriteString(conn, carrier.MagicHost+string(hello)+"\n"); err != nil {
		return false, fmt.Errorf("relay carrier hello: %w", err)
	}
	br := bufio.NewReader(conn)
	line, err := carrier.ReadLine(br, carrier.MaxHandshake)
	if err != nil {
		return false, fmt.Errorf("relay carrier handshake: %w", err)
	}
	challengeText, ok := strings.CutPrefix(line, carrier.MagicChallenge)
	if !ok {
		return false, fmt.Errorf("relay carrier refused: %s", strings.TrimSpace(strings.TrimPrefix(line+"\n", carrier.MagicErrorPrefix)))
	}
	var challenge carrier.HostChallenge
	if err := json.Unmarshal([]byte(challengeText), &challenge); err != nil || challenge.Nonce == "" {
		return false, fmt.Errorf("relay carrier sent a malformed challenge")
	}
	capability := ""
	if challenge.Multiplex {
		capability = "MUX1"
	}
	auth, err := json.Marshal(carrier.HostAuth{
		Multiplex: challenge.Multiplex,
		HostID:    h.cfg.ID,
		Nonce:     challenge.Nonce,
		Signature: identity.Sign(h.priv, identity.CarrierHostMessage(h.cfg.ID, capability, challenge.Nonce)),
	})
	if err != nil {
		return false, err
	}
	if _, err := io.WriteString(conn, carrier.MagicAuth+string(auth)+"\n"); err != nil {
		return false, fmt.Errorf("relay carrier proof: %w", err)
	}
	line, err = carrier.ReadLine(br, carrier.MaxHandshake)
	if err != nil {
		return false, fmt.Errorf("relay carrier handshake: %w", err)
	}
	if line+"\n" != carrier.MagicOK {
		reason := strings.TrimSpace(strings.TrimPrefix(line+"\n", carrier.MagicErrorPrefix))
		if reason == "" {
			reason = line
		}
		return false, fmt.Errorf("relay carrier refused: %s", reason)
	}
	_ = conn.SetDeadline(time.Time{})
	relayFrames := carrier.NewFrameReader(br)
	relaySend := carrier.NewFrameWriter(conn)

	h.carrierOnce.Do(func() { close(h.carrierReady) })
	if challenge.Multiplex {
		local.Close()
		return true, h.runMuxCarrier(conn, relayFrames, relaySend, relayAddr)
	}
	h.log.Info("carrier link established", "relay", relayAddr, "local", h.carrier.String())
	defer h.log.Info("carrier link closed", "relay", relayAddr)

	errs := make(chan error, 2)
	go func() {
		for {
			_ = conn.SetReadDeadline(time.Now().Add(carrierReadIdle))
			payload, err := relayFrames.ReadFrame()
			if err != nil {
				errs <- err
				return
			}
			if len(payload) == 0 {
				continue
			}
			if err := localSend.WriteFrame(payload); err != nil {
				errs <- err
				return
			}
		}
	}()
	go func() {
		for {
			payload, err := localFrames.ReadFrame()
			if err != nil {
				errs <- err
				return
			}
			if len(payload) == 0 {
				continue
			}
			if err := relaySend.WriteFrame(payload); err != nil {
				errs <- err
				return
			}
		}
	}()

	ticker := time.NewTicker(carrierKeepalive)
	defer ticker.Stop()
	for {
		select {
		case <-h.ctx.Done():
			return true, h.ctx.Err()
		case err := <-errs:
			return true, err
		case <-ticker.C:
			if !h.carrierTargetActive(relayAddr) {
				return true, fmt.Errorf("carrier endpoint changed")
			}
			if err := relaySend.WriteFrame(nil); err != nil {
				return true, err
			}
			if err := localSend.WriteFrame(nil); err != nil {
				return true, err
			}
		}
	}
}

func (h *HostAgent) refreshLoop() {
	for {
		h.mu.Lock()
		every := h.refresh
		h.mu.Unlock()
		select {
		case <-h.ctx.Done():
			return
		case <-time.After(every):
		}
		ctx, cancel := context.WithTimeout(h.ctx, 5*time.Second)
		reg, err := h.api.register(ctx, h.cfg.ID, h.cfg.OldID, h.priv, h.cfg.Fingerprint,
			h.cfg.WakeRelay, h.wakeTargets())
		cancel()
		if err != nil {
			h.log.Warn("registration refresh failed", "error", err)
			h.rotateServer("registration refresh failed")
			h.mu.Lock()
			h.refresh = 2 * time.Second
			h.mu.Unlock()
			continue
		}
		if err := h.checkRegistration(reg); err != nil {
			h.log.Warn("registration refresh was not trusted", "error", err)
			h.rotateServer("registration refresh was not trusted")
			h.mu.Lock()
			h.refresh = 5 * time.Second
			h.mu.Unlock()
			continue
		}
		// Policy failures are logged inside and retried by the next renewal.
		_ = h.applyRegistration(reg)
	}
}

// hostEventLoop keeps one long poll open so a policy change or issuer-key
// revocation reaches the host in seconds instead of waiting for the next
// registration. The loop is best effort: a failed poll backs off and the
// 60-second ticket lease remains the correctness bound.
func (h *HostAgent) hostEventLoop() {
	var after uint64
	retry := newRetryBackoff(hostEventRetryMin, hostEventRetryMax)
	for {
		if h.ctx.Err() != nil {
			return
		}
		ctx, cancel := context.WithTimeout(h.ctx, hostEventPollWait+15*time.Second)
		h.mu.Lock()
		controlEvents := h.controlEventsV2
		h.mu.Unlock()
		var controlSerial *uint64
		if controlEvents {
			serial := h.controlPollSerial()
			controlSerial = &serial
		}
		result, err := h.api.hostEvents(ctx, h.cfg.ID, after, h.priv, controlSerial)
		cancel()
		if err != nil {
			if h.ctx.Err() != nil {
				return
			}
			h.log.Debug("host event stream interrupted", "error", err)
			if !h.sleep(retry.Next()) {
				return
			}
			continue
		}
		after = result.Cursor
		policyError := h.applyHostEventsResult(result, controlEvents)
		if policyError == nil {
			retry.Reset()
			continue
		}
		// A persistent failure (bad signature, storage, unavailable signer)
		// returns the same snapshot immediately, so it backs off too.
		h.log.Warn("control policy event was not applied", "error", policyError)
		if !h.sleep(retry.Next()) {
			return
		}
	}
}

const (
	hostEventRetryMin = time.Second
	hostEventRetryMax = 30 * time.Second
)

// retryBackoff is a capped exponential delay. Each delay is jittered into
// [d/2, d] so many hosts that lost the same server do not retry in lockstep.
type retryBackoff struct {
	min, max, next time.Duration
	jitter         func(time.Duration) time.Duration
}

func newRetryBackoff(min, max time.Duration) *retryBackoff {
	return &retryBackoff{min: min, max: max, next: min, jitter: func(span time.Duration) time.Duration {
		return time.Duration(rand.Int64N(int64(span) + 1))
	}}
}

func (b *retryBackoff) Next() time.Duration {
	delay := b.next
	if delay < b.min {
		delay = b.min
	}
	b.next = delay * 2
	if b.next > b.max {
		b.next = b.max
	}
	half := delay / 2
	return delay - half + b.jitter(half)
}

func (b *retryBackoff) Reset() { b.next = b.min }

func (h *HostAgent) applyHostEvent(event hostEvent) {
	switch event.Kind {
	case "policy":
		managed := event.Managed != nil && *event.Managed
		var policy *DevicePolicy
		if managed {
			policy = &DevicePolicy{
				Mode:              event.Mode,
				PermissionCeiling: event.PermissionCeiling,
				PolicyVersion:     event.PolicyVersion,
				UpdatedAtMS:       event.UpdatedAtMS,
			}
		}
		// A base-policy push carries no control policy, so only a storage
		// failure can stop it.
		update, err := h.updatePolicy(policy, "", false)
		if err != nil {
			h.log.Error("cannot persist pushed device policy", "error", err)
			return
		}
		policy, changed := update.policy, update.changed
		if !changed {
			return
		}
		if policy == nil {
			h.log.Info("device policy removed; local authentication remains in effect")
		} else {
			h.log.Info("device policy pushed", "mode", policy.Mode,
				"version", policy.PolicyVersion, "permission_ceiling", policy.PermissionCeiling)
			if !policy.Valid() {
				h.log.Warn("unknown device policy mode; the host must keep this device managed",
					"mode", policy.Mode, "version", policy.PolicyVersion)
			}
			h.maybeReportPolicyReceipt(policy)
		}
		if h.cfg.OnRevoke != nil {
			h.cfg.OnRevoke(RevokeEvent{Kind: "policy", Reason: event.Reason, Policy: policy})
		}
		h.reportInfo()
	case "revoke":
		if event.Kid == "" {
			return
		}
		h.log.Warn("access key revoked; admitted sessions must end",
			"kid", event.Kid, "reason", event.Reason)
		if h.cfg.OnRevoke != nil {
			h.cfg.OnRevoke(RevokeEvent{Kind: "revoke", Kid: event.Kid, Reason: event.Reason})
		}
	}
}
