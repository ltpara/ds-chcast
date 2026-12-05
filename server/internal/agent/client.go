package agent

import (
	"bytes"
	"context"
	"crypto/ed25519"
	"crypto/tls"
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"net/url"
	"os"
	"runtime"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/ltpara/ds-chcast/server/internal/identity"
	"github.com/ltpara/ds-chcast/server/internal/netproxy"
	"github.com/ltpara/ds-chcast/server/internal/wake"
)

// Version is reported to the server as peer metadata and can be overridden at
// build time with -ldflags "-X .../internal/agent.Version=<version>".
var Version = "dev"

// softwareInfo is the server's SoftwareUpdate equivalent.
type softwareInfo struct {
	Version string `json:"version"`
	URL     string `json:"url"`
	// SHA256, Size and Signature are present when the server hosts the file
	// itself and signs the notice with its identity. The host agent needs all
	// three to verify a staged release before running it.
	SHA256    string `json:"sha256"`
	Size      int64  `json:"size"`
	Signature string `json:"signature"`
	// PublisherKeyID and PublisherSignature carry the publisher's detached
	// signature over the same release. They are absent on older servers.
	PublisherKeyID     string `json:"publisher_key_id"`
	PublisherSignature string `json:"publisher_sig"`
}

// updateAvailable mirrors RustDesk's SoftwareUpdate check: the server only
// answers when its version differs from the client's, so ordering is not used.
func (s *softwareInfo) updateAvailable() bool {
	return s != nil && s.URL != "" && s.Version != "" && s.Version != Version
}

type apiClient struct {
	mu        sync.Mutex
	base      string
	serverKey string
	http      *http.Client
	// poll serves the host event stream: a long poll must outlive the 5 s
	// control-plane timeout, so it relies on the caller's context instead.
	poll *http.Client
}

const hostEventPollWait = 25 * time.Second

func newAPIClient(base, serverKey string, tlsConfig *tls.Config, proxy *netproxy.Proxy) *apiClient {
	client := &http.Client{Timeout: 5 * time.Second}
	if tlsConfig != nil || proxy != nil {
		client.Transport = proxy.HTTPTransport(tlsConfig)
	}
	return &apiClient{
		base:      strings.TrimRight(base, "/"),
		serverKey: serverKey,
		http:      client,
		poll:      &http.Client{Transport: client.Transport},
	}
}

// hostAPIKey picks the registration credential, falling back to the
// management key when the deployment does not split them.
func hostAPIKey(cfg HostConfig) string {
	if cfg.HostKey != "" {
		return cfg.HostKey
	}
	return cfg.ServerKey
}

// viewerAPIKey picks the lookup credential. A signed-in account is the only
// identity that can satisfy a restricted device policy, so it wins over the
// shared link key; without one the legacy shared credential remains. An
// explicit emergency override uses the admin token instead and never mixes it
// with the viewer's ordinary account token.
func viewerAPIKey(cfg ViewerConfig) string {
	if cfg.Emergency != nil && cfg.Emergency.AdminToken != "" {
		return cfg.Emergency.AdminToken
	}
	if cfg.AccountToken != "" {
		return cfg.AccountToken
	}
	return punchAPIKey(cfg)
}

// punchAPIKey is the legacy punch proof credential. An account token is a
// bearer credential for lookup, not an HMAC key, so it must never leak into
// the wire punch proof.
func punchAPIKey(cfg ViewerConfig) string {
	if cfg.LinkKey != "" {
		return cfg.LinkKey
	}
	return cfg.ServerKey
}

// setBase points the client at another rendezvous server after a failover.
// In-flight requests keep the base they already read.
func (c *apiClient) setBase(base string) {
	base = strings.TrimRight(base, "/")
	c.mu.Lock()
	c.base = base
	c.mu.Unlock()
}

func (c *apiClient) endpoint() string {
	c.mu.Lock()
	defer c.mu.Unlock()
	return c.base
}

type registerResult struct {
	ID                string        `json:"id"`
	Relay             string        `json:"relay"`
	Relays            []string      `json:"relays"`
	Punch             string        `json:"punch"`
	PunchV6           string        `json:"punch_v6"`
	TCPPunch          string        `json:"tcp_punch"`
	Carrier           string        `json:"carrier"`
	CarrierV6         string        `json:"carrier_v6"`
	CarrierToken      string        `json:"carrier_token"`
	ExpiresInSec      int64         `json:"expires_in_sec"`
	PublicKey         string        `json:"public_key"`
	ServerPublicKey   string        `json:"server_public_key"`
	Binding           string        `json:"binding"`
	MigratedFrom      string        `json:"migrated_from"`
	Software          *softwareInfo `json:"software"`
	ConfigSerial      int64         `json:"config_serial"`
	RendezvousServers []string      `json:"rendezvous_servers"`
	// DevicePolicy is the managed-device statement. Nil keeps the unmanaged
	// local-authentication behavior.
	DevicePolicy         *DevicePolicy `json:"device_policy"`
	ControlPolicy        string        `json:"control_policy"`
	ControlEventsVersion uint32        `json:"control_events_version"`
	// Wake carries cross-subnet Wake-on-LAN jobs queued since the previous
	// registration. Only agents started with the relay enabled act on them.
	Wake []wake.Job `json:"wake"`
}

// transportCredential is one short-lived admission credential from the lookup.
// The agent treats the ticket as opaque and proves possession of the bound key
// when it presents the credential to a transport node.
type transportCredential struct {
	Ticket        string `json:"ticket"`
	Audience      string `json:"audience"`
	IssuedAtMS    int64  `json:"issued_at_ms"`
	ExpiresAtMS   int64  `json:"expires_at_ms"`
	ExpiresInMS   int64  `json:"expires_in_ms"`
	PolicyVersion uint32 `json:"policy_version"`
	Issuer        string `json:"issuer"`
	KeyID         string `json:"kid"`
	Subject       string `json:"subject"`
}

type lookupResult struct {
	ID              string   `json:"id"`
	Online          bool     `json:"online"`
	Candidate       string   `json:"candidate"`
	CandidateV6     string   `json:"candidate_v6"`
	Candidates      []string `json:"candidates"`
	Relay           string   `json:"relay"`
	Relays          []string `json:"relays"`
	Punch           string   `json:"punch"`
	PunchV6         string   `json:"punch_v6"`
	TCPPunch        string   `json:"tcp_punch"`
	Carrier         string   `json:"carrier"`
	CarrierV6       string   `json:"carrier_v6"`
	CarrierToken    string   `json:"carrier_token"`
	Fingerprint     string   `json:"fingerprint"`
	PublicKey       string   `json:"public_key"`
	ServerPublicKey string   `json:"server_public_key"`
	Binding         string   `json:"binding"`
	LocalAddrs      []string `json:"local_addrs"`
	LocalAddrsV6    []string `json:"local_addrs_v6"`
	NATType         string   `json:"nat_type"`
	UpnpPort        int      `json:"upnp_port"`
	LastSeenMS      int64    `json:"last_seen_ms"`
	ExpiresInMS     int64    `json:"expires_in_ms"`
	RelayOnly       bool     `json:"relay_only"`
	Transport       string   `json:"transport"`
	// TransportPunch authorizes this viewer's punch for a managed host. It is
	// absent when the deployment issues no transport credentials and the
	// lookup link key remains the punch credential.
	TransportPunch *transportCredential `json:"transport_punch"`
	// TransportRelay and TransportCarrier admit the same viewer to a relay port
	// and to the shared carrier. They carry the same binding as the punch
	// credential but a different audience, so one transport cannot stand in
	// for another.
	TransportRelay   *transportCredential `json:"transport_relay"`
	TransportCarrier *transportCredential `json:"transport_carrier"`
	// AccessTicket is only present on an emergency override response. The
	// viewer presents it, with its possession proof, when it opens the
	// application session.
	AccessTicket      *AccessTicket `json:"access_ticket"`
	Software          *softwareInfo `json:"software"`
	ConfigSerial      int64         `json:"config_serial"`
	RendezvousServers []string      `json:"rendezvous_servers"`
}

type apiError struct {
	Error string `json:"error"`
}

type apiStatusError struct {
	method, path, detail string
	status               int
}

func (e *apiStatusError) Error() string {
	return fmt.Sprintf("%s %s: %s", e.method, e.path, e.detail)
}

func (c *apiClient) register(ctx context.Context, id, oldID string, privateKey ed25519.PrivateKey, fingerprint string, wakeRelay bool, wakeTargets []string) (registerResult, error) {
	timestamp := time.Now().Unix()
	hostname, _ := os.Hostname()
	hostname = strings.TrimSpace(hostname)
	platform := runtime.GOOS + "/" + runtime.GOARCH
	body := map[string]any{
		"id":          id,
		"public_key":  identity.PublicKeyText(privateKey.Public().(ed25519.PublicKey)),
		"fingerprint": fingerprint,
		"hostname":    hostname,
		"platform":    platform,
		"version":     Version,
		"timestamp":   timestamp,
		"signature":   identity.Sign(privateKey, identity.RegisterMessage(id, fingerprint, timestamp)),
		"metadata_signature": identity.Sign(privateKey,
			identity.HostMetadataMessage(id, hostname, platform, Version)),
		"wake_relay":   wakeRelay,
		"wake_targets": wakeTargets,
	}
	if oldID != "" {
		body["old_id"] = oldID
		body["migrate_signature"] = identity.Sign(privateKey, identity.MigrateMessage(oldID, id, timestamp))
	}
	data, err := json.Marshal(body)
	if err != nil {
		return registerResult{}, err
	}
	var out registerResult
	if err := c.do(ctx, http.MethodPost, "/v1/hosts", data, &out); err != nil {
		return registerResult{}, err
	}
	return out, nil
}

// lookup asks for the host's current transport coordinates. transportKey is
// this viewer's ephemeral public key; when the server issues transport
// credentials it binds them to that key.
func (c *apiClient) lookup(ctx context.Context, id, transportKey string) (lookupResult, error) {
	path := "/v1/hosts/" + url.PathEscape(id)
	if transportKey != "" {
		path += "?transport_public_key=" + url.QueryEscape(transportKey)
	}
	var out lookupResult
	if err := c.do(ctx, http.MethodGet, path, nil, &out); err != nil {
		return lookupResult{}, err
	}
	return out, nil
}

// emergencyAccess asks the server for an explicit management override. The
// reply carries the same rendezvous fields as a lookup plus the access ticket
// and three transport credentials, all bound to the supplied public keys.
func (c *apiClient) emergencyAccess(ctx context.Context, id, clientKey, transportKey string,
	permissions uint32, reason string) (lookupResult, error) {
	body, err := json.Marshal(map[string]any{
		"peer_id":              id,
		"client_public_key":    clientKey,
		"transport_public_key": transportKey,
		"permissions":          permissions,
		"reason":               reason,
	})
	if err != nil {
		return lookupResult{}, err
	}
	var out lookupResult
	if err := c.do(ctx, http.MethodPost, "/v1/emergency-access", body, &out); err != nil {
		return lookupResult{}, err
	}
	return out, nil
}

func (c *apiClient) unregister(ctx context.Context, id string) error {
	return c.do(ctx, http.MethodDelete, "/v1/hosts/"+id, nil, nil)
}

// reportDevicePolicyReceipt posts the host-key-signed application result. The
// request goes to the same server that delivered the policy; a failed POST is
// retried by a later registration rather than blocking the read loop.
func (c *apiClient) reportDevicePolicyReceipt(ctx context.Context, peerID string, req policyReceiptRequest) error {
	data, err := json.Marshal(req)
	if err != nil {
		return err
	}
	return c.do(ctx, http.MethodPost,
		"/v1/device-policies/"+url.PathEscape(peerID)+"/receipt", data, nil)
}

// hostEvent is one statement on the host control stream. Policy events carry
// the new managed statement; revoke events name an issuer key that must no
// longer admit sessions.
type hostEvent struct {
	Seq               uint64 `json:"seq"`
	Kind              string `json:"kind"`
	Mode              string `json:"mode"`
	PermissionCeiling uint32 `json:"permission_ceiling"`
	PolicyVersion     uint32 `json:"policy_version"`
	UpdatedAtMS       int64  `json:"updated_at_ms"`
	Managed           *bool  `json:"managed"`
	Kid               string `json:"kid"`
	Reason            string `json:"reason"`
	AtMS              int64  `json:"at_ms"`
}

type hostEventsResult struct {
	Events                   []hostEvent   `json:"events"`
	Cursor                   uint64        `json:"cursor"`
	DevicePolicy             *DevicePolicy `json:"device_policy"`
	ControlPolicy            string        `json:"control_policy"`
	ControlPolicyUnavailable bool          `json:"control_policy_unavailable"`
}

// hostEvents long-polls the server for policy and key-revocation statements.
// The cursor and timestamp are signed with the device key, so a shared host
// credential cannot read another machine's stream.
func (c *apiClient) hostEvents(ctx context.Context, id string, after uint64, priv ed25519.PrivateKey, controlSerial *uint64) (hostEventsResult, error) {
	timestamp := time.Now().Unix()
	query := url.Values{}
	query.Set("after", strconv.FormatUint(after, 10))
	query.Set("wait_ms", strconv.FormatInt(hostEventPollWait.Milliseconds(), 10))
	query.Set("timestamp", strconv.FormatInt(timestamp, 10))
	message := identity.HostEventsSubscribeMessage(id, after, timestamp)
	if controlSerial != nil {
		query.Set("control_serial", strconv.FormatUint(*controlSerial, 10))
		message = identity.HostEventsControlSubscribeMessage(id, after, *controlSerial, timestamp)
	}
	query.Set("signature", identity.Sign(priv, message))
	var out hostEventsResult
	path := "/v1/hosts/" + url.PathEscape(id) + "/events?" + query.Encode()
	if err := c.doWith(ctx, c.poll, http.MethodGet, path, nil, &out); err != nil {
		return hostEventsResult{}, err
	}
	return out, nil
}

func (c *apiClient) do(ctx context.Context, method, path string, body []byte, out any) error {
	return c.doWith(ctx, c.http, method, path, body, out)
}

func (c *apiClient) doWith(ctx context.Context, client *http.Client, method, path string, body []byte, out any) error {
	var reader io.Reader
	if body != nil {
		reader = bytes.NewReader(body)
	}
	base := c.endpoint()
	req, err := http.NewRequestWithContext(ctx, method, base+path, reader)
	if err != nil {
		return err
	}
	if body != nil {
		req.Header.Set("Content-Type", "application/json")
	}
	if c.serverKey != "" {
		req.Header.Set("Authorization", "Bearer "+c.serverKey)
	}
	resp, err := client.Do(req)
	if err != nil {
		return fmt.Errorf("%s %s: %w", method, path, err)
	}
	defer resp.Body.Close()
	data, err := io.ReadAll(io.LimitReader(resp.Body, 1<<20))
	if err != nil {
		return fmt.Errorf("%s %s: read reply: %w", method, path, err)
	}
	if resp.StatusCode >= 300 {
		var e apiError
		detail := fmt.Sprintf("HTTP %d", resp.StatusCode)
		if json.Unmarshal(data, &e) == nil && e.Error != "" {
			detail = e.Error
		}
		return &apiStatusError{method: method, path: path, detail: detail, status: resp.StatusCode}
	}
	if out == nil {
		return nil
	}
	if err := json.Unmarshal(data, out); err != nil {
		return fmt.Errorf("%s %s: decode reply: %w", method, path, err)
	}
	return nil
}
