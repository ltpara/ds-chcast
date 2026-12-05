package api

import (
	"encoding/base64"
	"encoding/hex"
	"errors"
	"net/http"
	"sync"
	"time"

	"github.com/ltpara/ds-chcast/server/internal/account"
	"github.com/ltpara/ds-chcast/server/internal/acl"
)

const (
	// A signed snapshot is reused for the same host, serial and key for this
	// long. Ordinary history advances monotonically; detected restores are
	// blocked by the recovery probe before any cached signature is returned.
	controlPolicyCacheTTL = 30 * time.Second
	// Hosts are bounded by the registry; the cache is cleared instead of grown
	// past this many entries.
	controlPolicyCacheMax = 4096
	// A host whose role snapshot cannot be signed re-registers every lease;
	// the audit record and warning are repeated at most this often per host.
	controlPolicyUnavailableReport = 10 * time.Minute
)

type signedControlPolicy struct {
	serial  uint64
	kid     string
	device  *hostDevicePolicy
	encoded string
	at      time.Time
}

type controlPolicyCache struct {
	mu          sync.Mutex
	entries     map[string]signedControlPolicy
	unavailable map[string]time.Time
}

func (c *controlPolicyCache) get(peerID string, serial uint64, kid string, now time.Time) (signedControlPolicy, bool) {
	c.mu.Lock()
	defer c.mu.Unlock()
	entry, ok := c.entries[peerID]
	if !ok || entry.serial != serial || entry.kid != kid || now.Sub(entry.at) > controlPolicyCacheTTL {
		return signedControlPolicy{}, false
	}
	return entry, true
}

func (c *controlPolicyCache) put(peerID string, entry signedControlPolicy) {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.entries == nil || len(c.entries) >= controlPolicyCacheMax {
		c.entries = map[string]signedControlPolicy{}
	}
	c.entries[peerID] = entry
}

func (c *controlPolicyCache) clear() {
	c.mu.Lock()
	c.entries = nil
	c.mu.Unlock()
}

// reportUnavailable reports whether this host's unavailable role snapshot
// should be logged and audited now.
func (c *controlPolicyCache) reportUnavailable(peerID string, now time.Time) bool {
	c.mu.Lock()
	defer c.mu.Unlock()
	if last, ok := c.unavailable[peerID]; ok && now.Sub(last) < controlPolicyUnavailableReport {
		return false
	}
	if c.unavailable == nil || len(c.unavailable) >= controlPolicyCacheMax {
		c.unavailable = map[string]time.Time{}
	}
	c.unavailable[peerID] = now
	return true
}

// reportControlPolicyUnavailable logs and audits, at most once per host per
// controlPolicyUnavailableReport, a registration answered without its role
// snapshot.
func (s *server) reportControlPolicyUnavailable(r *http.Request, peerID string, cause error) {
	if !s.controlPolicies.reportUnavailable(peerID, time.Now()) {
		return
	}
	s.cfg.Logger.Warn("host registered without its signed control role policy; role-scoped access stays fail-closed",
		"id", peerID, "error", cause)
	s.recordAudit(r, "host", account.AuditControlRolePolicyUnavailable,
		"registration of "+peerID+" omitted its signed control role policy: "+cause.Error(), false)
}

// signedControlRolePolicy returns the host's signed complete role snapshot, or
// nil when it never had a role-bound subject. The cheap serial probe runs first
// so an unchanged snapshot is neither decoded nor re-signed; the issuer's
// revocation status is still checked on every call.
func (s *server) signedControlRolePolicy(peerID string) (*signedControlPolicy, error) {
	serial, err := s.cfg.Accounts.ControlRoleHostPolicySerial(peerID)
	if err != nil {
		return nil, err
	}
	if serial == 0 {
		return nil, nil
	}
	if s.accessIssuer == nil {
		return nil, errTicketNotConfigured
	}
	if s.accessIssuerRevoked() {
		return nil, errors.New("control policy issuer key is revoked or unavailable")
	}
	now := time.Now()
	kid := s.accessIssuer.KeyID()
	if entry, ok := s.controlPolicies.get(peerID, serial, kid, now); ok {
		return &entry, nil
	}
	state, err := s.cfg.Accounts.ControlRoleHostPolicy(peerID)
	if err != nil {
		return nil, err
	}
	if state == nil {
		return nil, nil
	}
	encoded, err := s.signControlRoleHostPolicy(state)
	if err != nil {
		return nil, err
	}
	entry := signedControlPolicy{serial: state.Serial, kid: kid, encoded: encoded, at: now}
	if state.Managed {
		entry.device = &hostDevicePolicy{Mode: state.Mode, PolicyVersion: state.PolicyVersion,
			PermissionCeiling: state.PermissionCeiling, UpdatedAtMS: state.UpdatedAtMS}
	}
	s.controlPolicies.put(peerID, entry)
	return &entry, nil
}

// signControlRoleHostPolicy signs one snapshot. The caller has checked that
// the configured issuer key is not revoked.
func (s *server) signControlRoleHostPolicy(state *account.ControlRoleHostPolicy) (string, error) {
	if s.accessIssuer == nil {
		return "", errTicketNotConfigured
	}
	policy := acl.ControlPolicy{HostID: state.PeerID, Serial: state.Serial, IssuedAt: time.Now().Unix()}
	for _, scope := range state.Scopes {
		record := acl.ControlPolicyScope{Subject: scope.Subject, Enabled: scope.Enabled,
			Disabled: scope.Disabled, PermissionCeiling: scope.PermissionCeiling}
		revision, err := hex.DecodeString(scope.Revision)
		if err != nil || len(revision) != len(record.Revision) {
			return "", errors.New("invalid persisted control role subject revision")
		}
		copy(record.Revision[:], revision)
		policy.Scopes = append(policy.Scopes, record)
	}
	signed, err := s.accessIssuer.SignControlPolicy(policy)
	if err != nil {
		return "", err
	}
	return base64.RawURLEncoding.EncodeToString(signed), nil
}
