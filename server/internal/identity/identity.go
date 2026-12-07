// Package identity implements the long-term host and server identities used by
// registration and the authenticated control plane. It mirrors RustDesk's
// RegisterPk/signed-id model with Ed25519 and unambiguous canonical messages.
package identity

import (
	"crypto/ed25519"
	"crypto/hmac"
	"crypto/rand"
	"crypto/sha256"
	"crypto/subtle"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"time"
)

const (
	// DomainRegister covers the HTTP registration proof.
	DomainRegister = "chast-register-v1"
	// DomainMigrate covers moving a durable peer identity from one id to
	// another. The signature is made with the key already bound to the old id,
	// which is what proves the caller owns it.
	DomainMigrate = "chast-id-migrate-v1"
	// DomainKeepalive covers the rendezvous keepalive challenge.
	DomainKeepalive = "chast-keepalive-v1"
	// DomainRelay covers the UDP relay host hello challenge.
	DomainRelay = "chast-relay-v1"
	// DomainCarrierHost covers the TCP/WebSocket relay host link challenge.
	DomainCarrierHost = "chast-carrier-host-v1"
	// DomainHostMetadata covers the hostname, platform and version a host
	// reports at registration. The host key signs the exact strings the server
	// stores and serves in lookups.
	DomainHostMetadata = "chast-host-metadata-v1"
	// DomainHostBinding covers the server-signed id/public-key/fingerprint blob.
	DomainHostBinding = "chast-host-binding-v1"
	// DomainPunch covers the viewer's server-key proof in a punch request.
	DomainPunch = "chast-punch-v1"
	// DomainTransportProof covers a viewer proving it holds the key bound to a
	// short-lived transport ticket. The audience names the transport purpose so
	// a proof for one path cannot be replayed on another.
	DomainTransportProof = "chast-transport-proof-v1"
	// DomainTCPPunch covers the host's announce on the server's TCP punch port.
	// A host signature is what lets the server relay an observed endpoint
	// without trusting an unauthenticated announce.
	DomainTCPPunch = "chast-tcp-punch-v1"
	// DomainTCPDirect covers the host hello on a punched TCP link, so a viewer
	// can prove the peer holding the socket really owns the host id.
	DomainTCPDirect = "chast-tcp-direct-v1"
	// DomainHostAudit covers a host reporting an inbound session or finished
	// file. The host key that owns the id signs the canonical fields, so a
	// leaked server key alone cannot fabricate host-side records.
	DomainHostAudit = "chast-host-audit-v1"
	// DomainHostRecordingUpload covers device-authenticated requests to archive
	// a finalized host recording. It is separate from audit reports and account
	// uploads so neither credential can be replayed as an archive operation.
	DomainHostRecordingUpload = "chast-host-recording-upload-v1"
	// DomainDevicePolicy covers a host acknowledging the policy version it
	// applied. The signature binds the receipt to the host id, so another
	// machine holding the shared host key cannot report on its behalf.
	DomainDevicePolicy   = "chast-device-policy-v1"
	DomainClientStrategy = "chast-client-strategy-v1"
	// DomainLiveConnections covers the native host's complete active-session
	// snapshots, command polls and exact disconnect receipts. It is separate
	// from completed-session audit so an old report cannot target a new viewer.
	DomainLiveConnections = "chast-live-connections-v1"
	// DomainHostEvents covers a host subscribing to its revocation event
	// stream. The device key binds the subscription to the host id, so the
	// shared host credential alone cannot read another device's events.
	DomainHostEvents = "chast-host-events-v1"
	// DomainSoftware covers the advertised software update: version, download
	// URL, SHA-256 and size. Clients that pin the server key can reject a
	// notice or binary swapped between the server and the download host.
	DomainSoftware = "chast-software-v1"
	// DomainSoftwarePublisher covers the publisher's detached signature on a
	// release. It is a second trust root: a compromised rendezvous server
	// still cannot publish a build the publisher did not sign.
	DomainSoftwarePublisher = "chast-software-publisher-v1"
)

var (
	ErrBadPublicKey = errors.New("public key must be 32 base64-encoded bytes")
	ErrBadSignature = errors.New("signature does not match the message")
	ErrBadBinding   = errors.New("host binding is malformed")
)

// PrivateKeyFromSecret derives a stable host key pair from the host secret.
// The secret never leaves the host; the server only learns the public key.
func PrivateKeyFromSecret(secret string) ed25519.PrivateKey {
	seed := sha256.Sum256([]byte("chast-host-identity-v1\n" + secret))
	return ed25519.NewKeyFromSeed(seed[:])
}

func PublicKeyText(pub ed25519.PublicKey) string {
	return base64.RawURLEncoding.EncodeToString(pub)
}

func ParsePublicKey(text string) (ed25519.PublicKey, error) {
	raw, err := base64.RawURLEncoding.DecodeString(strings.TrimSpace(text))
	if err != nil || len(raw) != ed25519.PublicKeySize {
		return nil, ErrBadPublicKey
	}
	return ed25519.PublicKey(raw), nil
}

func Sign(priv ed25519.PrivateKey, msg []byte) string {
	return base64.RawURLEncoding.EncodeToString(ed25519.Sign(priv, msg))
}

func Verify(pub ed25519.PublicKey, msg []byte, sigText string) bool {
	sig, err := base64.RawURLEncoding.DecodeString(strings.TrimSpace(sigText))
	if err != nil || len(sig) != ed25519.SignatureSize || len(pub) != ed25519.PublicKeySize {
		return false
	}
	return ed25519.Verify(pub, msg, sig)
}

// fieldsMessage length-prefixes every field so a separator inside an ID or
// fingerprint cannot be used to reuse a signature for a different message.
func fieldsMessage(domain string, fields ...string) []byte {
	var b strings.Builder
	b.WriteString(domain)
	for _, field := range fields {
		b.WriteByte('\n')
		b.WriteString(strconv.Itoa(len(field)))
		b.WriteByte(':')
		b.WriteString(field)
	}
	return []byte(b.String())
}

func RegisterMessage(id, fingerprint string, unix int64) []byte {
	return fieldsMessage(DomainRegister, id, fingerprint, strconv.FormatInt(unix, 10))
}

// MigrateMessage binds the old and new ids to the same timestamp as the
// registration proof. RustDesk compares a device uuid for the same purpose;
// an Ed25519 signature made by the key already bound to oldID is stronger,
// because only the holder of the host key can produce it.
func MigrateMessage(oldID, newID string, unix int64) []byte {
	return fieldsMessage(DomainMigrate, oldID, newID, strconv.FormatInt(unix, 10))
}

// TransportProofMessage binds a transport credential to one fresh exchange.
// The nonce is chosen by the viewer or minted by the transport node, and the
// timestamp keeps a captured proof from outliving the credential.
func TransportProofMessage(audience, hostID, nonce string, unix int64) []byte {
	return fieldsMessage(DomainTransportProof, audience, hostID, nonce, strconv.FormatInt(unix, 10))
}

func boolText(value bool) string {
	if value {
		return "1"
	}
	return "0"
}

// HostAuditSessionMessage binds one inbound session report. kind separates it
// from file reports so a signature cannot be replayed as the other kind.
func HostAuditSessionMessage(hostID, auditRef string, startedAt, endedAt int64,
	success bool, detail string) []byte {
	return fieldsMessage(DomainHostAudit, "session", hostID, auditRef,
		strconv.FormatInt(startedAt, 10), strconv.FormatInt(endedAt, 10),
		boolText(success), detail)
}

func HostAuditFileMessage(hostID, auditRef, direction, name string, size, occurredAt int64,
	success bool, detail string) []byte {
	return fieldsMessage(DomainHostAudit, "file", hostID, auditRef, direction, name,
		strconv.FormatInt(size, 10), strconv.FormatInt(occurredAt, 10),
		boolText(success), detail)
}

// HostAuditDenialMessage binds one refused Hello. A refusal has no audit
// reference, so the address, the denial code and the text the viewer was told
// identify it. The request timestamp is signed separately from the occurrence
// time so an old report cannot be made fresh by editing its envelope.
func HostAuditDenialMessage(hostID, address string, denial, occurredAt int64,
	detail string, timestamp int64) []byte {
	return fieldsMessage(DomainHostAudit, "denial", hostID, address,
		strconv.FormatInt(denial, 10), strconv.FormatInt(occurredAt, 10), detail,
		strconv.FormatInt(timestamp, 10))
}

// HostRecordingUploadMessage binds a resumable archive request to the device,
// HTTP operation, upload id, request timestamp, offset, declared size and
// operation-specific metadata. The transport must use TLS for non-loopback
// servers; chunk bytes are protected in transit by TLS and verified as a whole
// when the archive is completed.
func HostRecordingUploadMessage(hostID, method, uploadID string, timestamp,
	offset, size int64, metadata ...string) []byte {
	fields := []string{"upload", hostID, method, uploadID,
		strconv.FormatInt(timestamp, 10), strconv.FormatInt(offset, 10),
		strconv.FormatInt(size, 10)}
	fields = append(fields, metadata...)
	return fieldsMessage(DomainHostRecordingUpload, fields...)
}

// HostDevicePolicyReceiptMessage binds the exact version a host applied. The
// request timestamp is signed as well, so a captured success cannot be replayed
// as an acknowledgement of a later policy.
func HostDevicePolicyReceiptMessage(hostID string, version uint32, applied bool,
	detail string, timestamp int64) []byte {
	return fieldsMessage(DomainDevicePolicy, "receipt", hostID,
		strconv.FormatUint(uint64(version), 10), boolText(applied), detail,
		strconv.FormatInt(timestamp, 10))
}

// HostEventsSubscribeMessage binds a long-poll cursor to the device id. A
// captured subscription cannot be replayed for another host or cursor.
func HostEventsSubscribeMessage(hostID string, after uint64, timestamp int64) []byte {
	return fieldsMessage(DomainHostEvents, "subscribe", hostID,
		strconv.FormatUint(after, 10), strconv.FormatInt(timestamp, 10))
}

// The control-policy cursor is signed in a separate subscription domain.
// It is a delivery hint, never an application/cleanup acknowledgement.
func HostEventsControlSubscribeMessage(hostID string, after, controlSerial uint64, timestamp int64) []byte {
	return fieldsMessage("chast-host-events-v2", "subscribe", hostID,
		strconv.FormatUint(after, 10), strconv.FormatUint(controlSerial, 10), strconv.FormatInt(timestamp, 10))
}

// Client strategy messages use their own domain; a host event subscription
// or admission-policy receipt cannot be replayed as a configuration action.
func HostClientStrategyFetchMessage(hostID string, timestamp int64) []byte {
	return fieldsMessage(DomainClientStrategy, "fetch", hostID, "host", strconv.FormatInt(timestamp, 10))
}

func HostClientStrategyReceiptMessage(hostID string, canonicalReceipt []byte, timestamp int64) []byte {
	return fieldsMessage(DomainClientStrategy, "receipt", hostID, "host", string(canonicalReceipt), strconv.FormatInt(timestamp, 10))
}

func HostControlRoleReceiptMessage(hostID string, canonicalReceipt []byte, timestamp int64) []byte {
	return fieldsMessage("chast-control-role-receipt-v1", "receipt", hostID, string(canonicalReceipt), strconv.FormatInt(timestamp, 10))
}

func HostLiveSnapshotMessage(hostID, runtimeID string, sequence uint64, terminal bool,
	digest string, timestamp int64) []byte {
	return fieldsMessage(DomainLiveConnections, "snapshot", hostID,
		strings.ToLower(runtimeID), strconv.FormatUint(sequence, 10), boolText(terminal),
		strings.ToLower(digest), strconv.FormatInt(timestamp, 10))
}

func HostLiveCommandsFetchMessage(hostID, runtimeID string, timestamp int64) []byte {
	return fieldsMessage(DomainLiveConnections, "commands", hostID,
		strings.ToLower(runtimeID), strconv.FormatInt(timestamp, 10))
}

// ServerLiveCommandsResponseMessage binds a command response to the exact host,
// runtime and request timestamp. The host agent verifies this with the pinned
// server key before persisting or executing anything from the reply.
func ServerLiveCommandsResponseMessage(hostID, runtimeID string, timestamp int64,
	digest string) []byte {
	return fieldsMessage(DomainLiveConnections, "commands-response", hostID,
		strings.ToLower(runtimeID), strconv.FormatInt(timestamp, 10),
		strings.ToLower(digest))
}

func HostLiveReceiptMessage(hostID, runtimeID string, receiptSequence uint64,
	commandID, status string, confirmedAbsent bool, detail string, timestamp int64) []byte {
	return fieldsMessage(DomainLiveConnections, "receipt", hostID,
		strings.ToLower(runtimeID), strconv.FormatUint(receiptSequence, 10),
		commandID, status, boolText(confirmedAbsent), detail,
		strconv.FormatInt(timestamp, 10))
}

// SoftwareMessage binds the update notice fields a client verifies before
// trusting a downloaded binary.
func SoftwareMessage(version, downloadURL, digest string, size int64) []byte {
	return fieldsMessage(DomainSoftware, version, downloadURL, digest, strconv.FormatInt(size, 10))
}

// SignSoftware signs one update notice with the server identity.
func (s *Server) SignSoftware(version, downloadURL, digest string, size int64) (string, error) {
	if s == nil {
		return "", errors.New("software notice needs a server identity")
	}
	if version == "" || downloadURL == "" || digest == "" || size <= 0 {
		return "", errors.New("software notice needs version, url, digest and a positive size")
	}
	return Sign(s.priv, SoftwareMessage(version, downloadURL, digest, size)), nil
}

// PublisherKeyID derives the short identifier advertised with a release from
// the publisher public key. Pins compare this id first, so a notice cannot
// silently select a different key.
func PublisherKeyID(publicKeyText string) (string, error) {
	pub, err := ParsePublicKey(publicKeyText)
	if err != nil {
		return "", err
	}
	sum := sha256.Sum256(pub)
	return hex.EncodeToString(sum[:8]), nil
}

// PublisherKey is one pinned release-signing key. ParsePublisherKeys keeps
// the key text so callers can report which configured key accepted a release.
type PublisherKey struct {
	KeyID  string
	Text   string
	Public ed25519.PublicKey
}

// ParsePublisherKeys validates a rotation set of pinned publisher keys. Empty
// entries are ignored so a repeated CLI flag can be absent, but a set that
// contains duplicates or more than eight keys is rejected: key selection must
// remain deterministic and operationally auditable.
func ParsePublisherKeys(values []string) ([]PublisherKey, error) {
	keys := make([]PublisherKey, 0, len(values))
	seenIDs := make(map[string]struct{}, len(values))
	seenText := make(map[string]struct{}, len(values))
	for _, raw := range values {
		text := strings.TrimSpace(raw)
		if text == "" {
			continue
		}
		pub, err := ParsePublicKey(text)
		if err != nil {
			return nil, err
		}
		canonical := PublicKeyText(pub)
		keyID, err := PublisherKeyID(canonical)
		if err != nil {
			return nil, err
		}
		if _, exists := seenIDs[keyID]; exists {
			return nil, fmt.Errorf("duplicate publisher key id %s", keyID)
		}
		if _, exists := seenText[canonical]; exists {
			return nil, fmt.Errorf("duplicate publisher public key %s", canonical)
		}
		seenIDs[keyID] = struct{}{}
		seenText[canonical] = struct{}{}
		keys = append(keys, PublisherKey{KeyID: keyID, Text: canonical, Public: pub})
		if len(keys) > 8 {
			return nil, errors.New("at most eight publisher keys may be pinned")
		}
	}
	return keys, nil
}

// PublisherSoftwareMessage binds the publisher key id and every release field
// the publisher signs. It deliberately includes the size as well as the digest
// so a truncated release cannot reuse a signature.
func PublisherSoftwareMessage(keyID, version, downloadURL, digest string, size int64) []byte {
	return fieldsMessage(DomainSoftwarePublisher, strings.ToLower(keyID), version,
		downloadURL, digest, strconv.FormatInt(size, 10))
}

// SignSoftwarePublisher signs one release with the publisher key. The private
// key is normally held offline; chast-publish writes the detached sidecar the
// server advertises.
func SignSoftwarePublisher(priv ed25519.PrivateKey, keyID, version, downloadURL, digest string,
	size int64) (string, error) {
	if len(priv) != ed25519.PrivateKeySize {
		return "", errors.New("publisher private key must be a 64-byte Ed25519 key")
	}
	if keyID == "" || version == "" || downloadURL == "" || digest == "" || size <= 0 {
		return "", errors.New("publisher signature needs key id, version, url, digest and a positive size")
	}
	return Sign(priv, PublisherSoftwareMessage(keyID, version, downloadURL, digest, size)), nil
}

// SignSoftwarePublisher signs with this identity's private key.
func (s *Server) SignSoftwarePublisher(keyID, version, downloadURL, digest string,
	size int64) (string, error) {
	if s == nil {
		return "", errors.New("publisher signature needs a publisher identity")
	}
	return SignSoftwarePublisher(s.priv, keyID, version, downloadURL, digest, size)
}

// SignReleaseManifest signs the exact canonical manifest bytes installed with
// the host. The manifest carries its own domain magic, so no extra prefix is
// added here.
func (s *Server) SignReleaseManifest(manifest []byte) (string, error) {
	return s.SignPayload(manifest)
}

// SignPayload signs caller-provided canonical bytes with the server identity.
// The caller is responsible for including a schema or domain marker, as the
// release manifest and release record both do.
func (s *Server) SignPayload(payload []byte) (string, error) {
	if s == nil {
		return "", errors.New("signing needs a publisher identity")
	}
	if len(payload) == 0 {
		return "", errors.New("signed payload is empty")
	}
	return Sign(s.priv, payload), nil
}

// HostMetadataMessage binds the display metadata to the host identity. A
// viewer holding the host public key can recompute it from a lookup response,
// so a rendezvous server or a server-key holder cannot alter the reported
// hostname, platform or version without invalidating the signature.
func HostMetadataMessage(id, hostname, platform, version string) []byte {
	return fieldsMessage(DomainHostMetadata, id, hostname, platform, version)
}

func KeepaliveMessage(id, candidate, nonce string) []byte {
	return fieldsMessage(DomainKeepalive, id, candidate, nonce)
}

func RelayMessage(id string, port int, candidate, nonce string) []byte {
	return fieldsMessage(DomainRelay, id, strconv.Itoa(port), candidate, nonce)
}

func CarrierHostMessage(id, candidate, nonce string) []byte {
	return fieldsMessage(DomainCarrierHost, id, candidate, nonce)
}

func PunchMessage(id, nonce string, unix int64) []byte {
	return fieldsMessage(DomainPunch, id, nonce, strconv.FormatInt(unix, 10))
}

// TCPPunchMessage binds one half of a TCP punch announce. role keeps a host
// signature from being replayable as a viewer proof.
func TCPPunchMessage(id, nonce, role string, unix int64) []byte {
	return fieldsMessage(DomainTCPPunch, id, nonce, role, strconv.FormatInt(unix, 10))
}

// RendezvousControlMessage binds the challenge to both peers' fresh nonces.
// Separate roles prevent a server challenge being replayed as a host proof.
func RendezvousControlMessage(role, id, clientNonce, serverNonce string) []byte {
	return fieldsMessage("chast-rendezvous-control-v1", role, id, clientNonce, serverNonce)
}

func RendezvousTriggerMessage(id, connectionNonce, nonce, candidate, nat string, local bool, unix int64) []byte {
	return fieldsMessage("chast-rendezvous-trigger-v1", id, connectionNonce, nonce, candidate, nat, strconv.FormatBool(local), strconv.FormatInt(unix, 10))
}

func TCPPunchDeclineMessage(id, nonce, reason string, unix int64) []byte {
	return fieldsMessage("chast-tcp-decline-v1", id, nonce, reason, strconv.FormatInt(unix, 10))
}

// LocalAddrMessage binds the LAN candidates a host reports on demand. The
// nonce echoes the punch that asked, so an old answer cannot refresh a later
// one, and the count keeps a truncated list from verifying.
func LocalAddrMessage(id, nonce string, localAddrs []string, unix int64) []byte {
	fields := make([]string, 0, len(localAddrs)+4)
	fields = append(fields, id, nonce, strconv.Itoa(len(localAddrs)))
	fields = append(fields, localAddrs...)
	fields = append(fields, strconv.FormatInt(unix, 10))
	return fieldsMessage("chast-local-addr-v1", fields...)
}

func (s *Server) SignRendezvousChallenge(id, clientNonce, serverNonce string) string {
	return Sign(s.priv, RendezvousControlMessage("server", id, clientNonce, serverNonce))
}

func (s *Server) SignRendezvousTrigger(id, connectionNonce, nonce, candidate, nat string, local bool, unix int64) string {
	return Sign(s.priv, RendezvousTriggerMessage(id, connectionNonce, nonce, candidate, nat, local, unix))
}

func (s *Server) SignLiveCommandsResponse(hostID, runtimeID string, timestamp int64,
	digest string) string {
	return Sign(s.priv, ServerLiveCommandsResponseMessage(
		hostID, runtimeID, timestamp, digest))
}

// TCPDirectMessage binds the host hello a viewer checks on a punched TCP
// socket. The nonce ties the socket to the punch that produced it.
func TCPDirectMessage(id, nonce string, unix int64) []byte {
	return fieldsMessage(DomainTCPDirect, id, nonce, strconv.FormatInt(unix, 10))
}

// PunchAuth proves knowledge of the server key without putting the key itself
// on the wire. Punch datagrams are UDP and may be observed, so a MAC over the
// target and timestamp is used instead of a bearer value.
func PunchAuth(serverKey, id, nonce string, unix int64) string {
	mac := hmac.New(sha256.New, []byte(serverKey))
	mac.Write(PunchMessage(id, nonce, unix))
	return hex.EncodeToString(mac.Sum(nil))
}

// CheckPunchAuth verifies a punch proof and bounds its age. An empty server
// key keeps deployments that do not use authentication working unchanged.
func CheckPunchAuth(serverKey, id, nonce, auth string, unix int64, now time.Time, window time.Duration) bool {
	if serverKey == "" {
		return true
	}
	delta := now.Unix() - unix
	if delta < 0 {
		delta = -delta
	}
	if delta > int64(window/time.Second) {
		return false
	}
	expected := PunchAuth(serverKey, id, nonce, unix)
	return subtle.ConstantTimeCompare([]byte(expected), []byte(auth)) == 1
}

// HostBinding is the server-signed proof that a host public key and optional
// certificate fingerprint belong to an ID. It corresponds to RustDesk's
// signed IdPk returned in punch and relay responses.
type HostBinding struct {
	Version     int    `json:"v"`
	ID          string `json:"id"`
	PublicKey   string `json:"pk"`
	Fingerprint string `json:"fp,omitempty"`
	IssuedAt    int64  `json:"iat"`
}

// Server is the rendezvous server identity. Its public key is what clients pin
// to verify host bindings; it must survive restarts to remain meaningful.
type Server struct {
	priv ed25519.PrivateKey
	pub  ed25519.PublicKey
}

func NewServer(priv ed25519.PrivateKey) *Server {
	pub := priv.Public().(ed25519.PublicKey)
	return &Server{priv: priv, pub: pub}
}

func NewServerFromSeed(seed []byte) (*Server, error) {
	if len(seed) != ed25519.SeedSize {
		return nil, fmt.Errorf("server identity seed must be %d bytes", ed25519.SeedSize)
	}
	return NewServer(ed25519.NewKeyFromSeed(seed)), nil
}

func GenerateServer() (*Server, error) {
	_, priv, err := ed25519.GenerateKey(rand.Reader)
	if err != nil {
		return nil, err
	}
	return NewServer(priv), nil
}

// LoadOrCreateServer reads a base64 Ed25519 seed, generating and persisting one
// on first use. The file is created with owner-only permissions.
func LoadOrCreateServer(path string) (*Server, error) {
	if path == "" {
		return GenerateServer()
	}
	data, err := os.ReadFile(path)
	if err == nil {
		seed, decErr := base64.RawURLEncoding.DecodeString(strings.TrimSpace(string(data)))
		if decErr != nil {
			return nil, fmt.Errorf("server identity %s: %w", path, decErr)
		}
		return NewServerFromSeed(seed)
	}
	if !errors.Is(err, os.ErrNotExist) {
		return nil, fmt.Errorf("server identity %s: %w", path, err)
	}
	seed := make([]byte, ed25519.SeedSize)
	if _, err := rand.Read(seed); err != nil {
		return nil, fmt.Errorf("generate server identity: %w", err)
	}
	if err := os.MkdirAll(filepath.Dir(path), 0o700); err != nil && filepath.Dir(path) != "." {
		return nil, fmt.Errorf("server identity directory: %w", err)
	}
	if err := writeAtomic(path, []byte(base64.RawURLEncoding.EncodeToString(seed)+"\n"), 0o600); err != nil {
		return nil, fmt.Errorf("server identity %s: %w", path, err)
	}
	return NewServerFromSeed(seed)
}

func (s *Server) PublicKeyText() string {
	if s == nil {
		return ""
	}
	return PublicKeyText(s.pub)
}

func (s *Server) SignHostBinding(id string, hostPub ed25519.PublicKey, fingerprint string, now time.Time) (string, error) {
	if !validID(id) {
		return "", fmt.Errorf("invalid host id for binding")
	}
	if len(hostPub) != ed25519.PublicKeySize {
		return "", ErrBadPublicKey
	}
	payload, err := json.Marshal(HostBinding{
		Version:     1,
		ID:          id,
		PublicKey:   PublicKeyText(hostPub),
		Fingerprint: fingerprint,
		IssuedAt:    now.Unix(),
	})
	if err != nil {
		return "", err
	}
	sig := ed25519.Sign(s.priv, fieldsMessage(DomainHostBinding, string(payload)))
	return base64.RawURLEncoding.EncodeToString(payload) + "." +
		base64.RawURLEncoding.EncodeToString(sig), nil
}

func VerifyHostBinding(text, serverPubText string) (HostBinding, error) {
	serverPub, err := ParsePublicKey(serverPubText)
	if err != nil {
		return HostBinding{}, err
	}
	parts := strings.Split(strings.TrimSpace(text), ".")
	if len(parts) != 2 {
		return HostBinding{}, ErrBadBinding
	}
	payload, err := base64.RawURLEncoding.DecodeString(parts[0])
	if err != nil {
		return HostBinding{}, ErrBadBinding
	}
	sig, err := base64.RawURLEncoding.DecodeString(parts[1])
	if err != nil || !ed25519.Verify(serverPub, fieldsMessage(DomainHostBinding, string(payload)), sig) {
		return HostBinding{}, ErrBadSignature
	}
	var binding HostBinding
	if err := json.Unmarshal(payload, &binding); err != nil {
		return HostBinding{}, ErrBadBinding
	}
	if binding.Version != 1 || binding.ID == "" {
		return HostBinding{}, ErrBadBinding
	}
	if _, err := ParsePublicKey(binding.PublicKey); err != nil {
		return HostBinding{}, ErrBadBinding
	}
	return binding, nil
}

func validID(id string) bool {
	if len(id) == 0 || len(id) > 64 {
		return false
	}
	for _, r := range id {
		switch {
		case r >= 'A' && r <= 'Z':
		case r >= 'a' && r <= 'z':
		case r >= '0' && r <= '9':
		case r == '_' || r == '.' || r == '-':
		default:
			return false
		}
	}
	return true
}

func writeAtomic(path string, data []byte, mode os.FileMode) error {
	dir := filepath.Dir(path)
	tmp, err := os.CreateTemp(dir, ".chast-identity-*")
	if err != nil {
		return err
	}
	tmpName := tmp.Name()
	defer os.Remove(tmpName)
	if err := tmp.Chmod(mode); err != nil {
		tmp.Close()
		return err
	}
	if _, err := tmp.Write(data); err != nil {
		tmp.Close()
		return err
	}
	if err := tmp.Sync(); err != nil {
		tmp.Close()
		return err
	}
	if err := tmp.Close(); err != nil {
		return err
	}
	return os.Rename(tmpName, path)
}

// TCPPunchLocalMessage authenticates the private address returned on a LAN path.
func TCPPunchLocalMessage(id, nonce, candidate string, unix int64) []byte {
	return fieldsMessage("chast-tcp-local-v1", id, nonce, candidate, strconv.FormatInt(unix, 10))
}
