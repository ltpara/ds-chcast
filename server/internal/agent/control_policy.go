package agent

import (
	"encoding/base64"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"time"

	"github.com/ltpara/ds-chcast/server/internal/acl"
)

const controlPolicyJournalSuffix = ".control-policy"

// MaxAccessPins matches the native host: one access_kid/access_public_key
// primary pin plus at most eight access_key rotation pins.
const MaxAccessPins = 9

// errControlTrustUnset means no administrator pins are configured; control
// policies are then neither verified nor journaled by the agent.
var errControlTrustUnset = errors.New("control-policy delivery is disabled: no administrator-pinned access keys")

// ParseAccessPins turns repeated "kid:base64url-public-key" values into the
// pin map. Like the native host it trims both parts and tolerates a repeated
// kid with the same key; a kid repeated with a different key is an error.
func ParseAccessPins(values []string) (map[string]string, error) {
	pins := make(map[string]string, len(values))
	for _, value := range values {
		kid, public, ok := strings.Cut(value, ":")
		kid, public = strings.TrimSpace(kid), strings.TrimSpace(public)
		if !ok || kid == "" || public == "" {
			return nil, fmt.Errorf("access pin %q must be kid:public-key", value)
		}
		if err := addAccessPin(pins, kid, public); err != nil {
			return nil, err
		}
	}
	if len(pins) > MaxAccessPins {
		return nil, fmt.Errorf("at most %d access pins are supported, got %d", MaxAccessPins, len(pins))
	}
	return pins, nil
}

func addAccessPin(pins map[string]string, kid, public string) error {
	if existing, ok := pins[kid]; ok && existing != public {
		return fmt.Errorf("access pin %q is repeated with a different key", kid)
	}
	pins[kid] = public
	return nil
}

// newControlPolicyVerifier returns nil, nil when no trust is configured. Any
// error is a configuration problem: the caller logs it and runs with
// control-policy delivery disabled; it never stops the agent.
func newControlPolicyVerifier(cfg HostConfig) (*acl.Verifier, error) {
	issuer := strings.TrimSpace(cfg.AccessIssuer)
	if issuer == "" && len(cfg.AccessKeys) == 0 {
		return nil, nil
	}
	if issuer == "" {
		return nil, errors.New("control policy trust has pinned access keys but no access issuer")
	}
	if len(cfg.AccessKeys) == 0 {
		return nil, errors.New("control policy trust has an access issuer but no pinned access keys")
	}
	pins := make(map[string]string, len(cfg.AccessKeys))
	for kid, public := range cfg.AccessKeys {
		if err := addAccessPin(pins, strings.TrimSpace(kid), strings.TrimSpace(public)); err != nil {
			return nil, err
		}
	}
	if len(pins) > MaxAccessPins {
		return nil, fmt.Errorf("control policy trust supports at most %d pinned access keys, got %d", MaxAccessPins, len(pins))
	}
	verifier := acl.NewVerifier(issuer, "device:"+cfg.ID)
	for kid, public := range pins {
		if err := verifier.PinKey(kid, public); err != nil {
			return nil, fmt.Errorf("control policy key pin %q: %w", kid, err)
		}
	}
	return verifier, nil
}

// controlTrust builds the verifier on first use. A nil verifier always comes
// with an error that explains why delivery is disabled.
func (h *HostAgent) controlTrust() (*acl.Verifier, error) {
	if h.controlVerifier != nil {
		return h.controlVerifier, nil
	}
	verifier, err := newControlPolicyVerifier(h.cfg)
	if err != nil {
		return nil, fmt.Errorf("control-policy delivery is disabled: %w", err)
	}
	if verifier == nil {
		return nil, errControlTrustUnset
	}
	h.controlVerifier = verifier
	return verifier, nil
}

// controlTrusted reports whether control-policy delivery is enabled.
func (h *HostAgent) controlTrusted() bool {
	h.policyMu.Lock()
	defer h.policyMu.Unlock()
	verifier, _ := h.controlTrust()
	return verifier != nil
}

func (h *HostAgent) verifyControlPolicy(encoded string) (acl.ControlPolicy, error) {
	if _, err := h.controlTrust(); err != nil {
		return acl.ControlPolicy{}, err
	}
	if len(encoded) > (acl.MaxControlPolicyBytes*4/3 + 4) {
		return acl.ControlPolicy{}, acl.ErrTooLarge
	}
	signed, err := base64.RawURLEncoding.Strict().DecodeString(encoded)
	if err != nil {
		return acl.ControlPolicy{}, fmt.Errorf("control policy encoding: %w", err)
	}
	if base64.RawURLEncoding.EncodeToString(signed) != encoded {
		return acl.ControlPolicy{}, errors.New("control policy encoding is not canonical")
	}
	return h.controlVerifier.VerifyControlPolicy(signed, h.cfg.ID)
}

func sameBaseDevicePolicy(a, b *DevicePolicy) bool {
	if a == nil || b == nil {
		return a == nil && b == nil
	}
	one, two := *a, *b
	one.ControlPolicy, two.ControlPolicy = "", ""
	return one == two
}

func (h *HostAgent) writePolicyState(path string, policy *DevicePolicy) error {
	if h.policyWrite != nil {
		return h.policyWrite(path, policy, time.Now())
	}
	return savePolicyState(path, policy, time.Now())
}

func (h *HostAgent) policyFileLock() (func(), error) {
	if h.cfg.PolicyState == "" {
		return func() {}, nil
	}
	if err := os.MkdirAll(filepath.Dir(h.cfg.PolicyState), 0700); err != nil {
		return nil, err
	}
	return acquirePolicyStateLock(h.cfg.PolicyState)
}

// The journal holds the full signed policy and its effective managed marker.
// Its numeric metadata is never a high water; only the verified CRP1 serial is.
// A committed journal repairs a missing, malformed or older marker after a
// crash between the two atomic replacements. Corrupt journals fail closed.
func (h *HostAgent) restorePolicyStateLocked() error {
	if h.cfg.PolicyState == "" {
		return nil
	}
	h.journalOnDisk = nil
	if verifier, _ := h.controlTrust(); verifier == nil {
		return h.restoreUntrustedPolicyStateLocked()
	}
	marker, markerExists, markerErr := loadPolicyState(h.cfg.PolicyState)
	journal, journalExists, journalErr := loadPolicyState(h.cfg.PolicyState + controlPolicyJournalSuffix)
	if journalErr != nil {
		return fmt.Errorf("control policy journal: %w", journalErr)
	}
	if !journalExists {
		if markerErr != nil {
			return markerErr
		}
		if marker != nil && marker.ControlPolicy != "" {
			return errors.New("known control policy has no durable journal")
		}
		h.mu.Lock()
		if markerExists && h.policySaved {
			h.policy = marker
		}
		h.mu.Unlock()
		return nil
	}
	if journal == nil || journal.ControlPolicy == "" {
		return errors.New("control policy journal has no managed signed snapshot")
	}
	verified, err := h.verifyControlPolicy(journal.ControlPolicy)
	if err != nil {
		return fmt.Errorf("control policy journal signature: %w", err)
	}
	candidate := h.controlGuard
	if err := candidate.Apply(verified); err != nil {
		return err
	}
	h.journalOnDisk = cloneDevicePolicy(journal)
	selected := journal
	if markerErr == nil && marker != nil && marker.ControlPolicy != "" && marker.ControlPolicy != journal.ControlPolicy {
		current, err := h.verifyControlPolicy(marker.ControlPolicy)
		if err == nil && current.Serial >= verified.Serial {
			if err := candidate.Apply(current); err != nil {
				return err
			}
			selected = marker
			if err := h.writePolicyState(h.cfg.PolicyState+controlPolicyJournalSuffix, selected); err != nil {
				h.journalOnDisk = nil
				return err
			}
			h.journalOnDisk = cloneDevicePolicy(selected)
		}
	}
	// The durable high water survives a marker repair failure too. It can only
	// move forward while this process owns the writer lock.
	h.controlGuard, h.controlRaw = candidate, selected.ControlPolicy
	h.mu.Lock()
	if h.policy == nil || h.policy.ControlPolicy != selected.ControlPolicy {
		h.controlNotifyPending = true
	}
	h.mu.Unlock()
	if markerErr != nil || !markerExists || !sameDevicePolicy(marker, selected) {
		if err := h.writePolicyState(h.cfg.PolicyState, selected); err != nil {
			h.mu.Lock()
			h.policySaved = false
			h.mu.Unlock()
			return err
		}
	}
	h.mu.Lock()
	h.policy, h.policySaved = cloneDevicePolicy(selected), true
	h.mu.Unlock()
	return nil
}

// Without trusted pins the agent cannot judge a signed role state, so it
// neither reads nor writes the journal. The marker's control_policy bytes are
// kept verbatim for the native host, which verifies them with its own pins and
// fails closed on its own; only the base policy keeps flowing.
func (h *HostAgent) restoreUntrustedPolicyStateLocked() error {
	marker, markerExists, err := loadPolicyState(h.cfg.PolicyState)
	if err != nil {
		return err
	}
	h.mu.Lock()
	if markerExists && h.policySaved {
		h.policy = marker
	}
	h.mu.Unlock()
	return nil
}

func (h *HostAgent) restorePolicyState() error {
	h.policyMu.Lock()
	defer h.policyMu.Unlock()
	unlock, err := h.policyFileLock()
	if err != nil {
		return err
	}
	defer unlock()
	h.mu.Lock()
	h.policySaved = true
	h.mu.Unlock()
	return h.restorePolicyStateLocked()
}

// policyUpdate is the outcome of one policy update. controlErr means the signed
// control policy was not applied (delivery disabled, no durable path, bad
// signature, rollback, omitted snapshot): the known role state was retained
// and the base device policy was still applied and persisted.
type policyUpdate struct {
	policy      *DevicePolicy
	changed     bool
	roleChanged bool
	controlErr  error
}

// full is a registration's complete snapshot. An ordinary pushed base-policy
// update may omit CRP1 and must retain the existing field. A full registration
// cannot erase known role state. A returned error (writer lock, journal
// restore or a failed write) means nothing was applied; failed writes never
// emit an application event and leave the state unsaved for the next retry.
func (h *HostAgent) updatePolicy(base *DevicePolicy, encoded string, full bool) (policyUpdate, error) {
	h.policyMu.Lock()
	defer h.policyMu.Unlock()
	unlock, err := h.policyFileLock()
	if err != nil {
		h.mu.Lock()
		h.policySaved = false
		h.mu.Unlock()
		return policyUpdate{}, err
	}
	defer unlock()
	h.mu.Lock()
	previous := cloneDevicePolicy(h.policy)
	wasSaved := h.policySaved
	h.mu.Unlock()
	if err := h.restorePolicyStateLocked(); err != nil {
		return policyUpdate{}, err
	}
	verifier, trustErr := h.controlTrust()
	h.mu.Lock()
	current := cloneDevicePolicy(h.policy)
	h.mu.Unlock()
	policy := cloneDevicePolicy(base)
	if policy != nil && current != nil && policy.PolicyVersion < current.PolicyVersion {
		policy = cloneDevicePolicy(current)
	}
	candidate := h.controlGuard
	newRaw := h.controlRaw
	var controlErr error
	switch {
	case verifier == nil:
		// Untrusted: keep whatever signed bytes the marker already holds.
		if current != nil {
			newRaw = current.ControlPolicy
		}
		if encoded != "" {
			controlErr = trustErr
		}
	case encoded != "":
		next, raw, err := h.verifyControlCandidate(candidate, newRaw, encoded, policy == nil)
		if err != nil {
			controlErr = err
		} else {
			candidate, newRaw = next, raw
		}
	case full && candidate.Initialized():
		controlErr = errors.New("registration omitted the known control policy")
	}
	if newRaw != "" {
		if policy == nil {
			// Removing the base device policy cannot remove its role/tombstone
			// gate. Explicit retirement is a separate, not-yet-enabled protocol.
			policy = cloneDevicePolicy(current)
			if policy == nil {
				policy = &DevicePolicy{Mode: "restricted", PolicyVersion: 1}
			}
		}
		policy.ControlPolicy = newRaw
	}
	changed := !sameDevicePolicy(previous, policy)
	roleChanged := verifier != nil && (h.controlNotifyPending || (previous == nil && newRaw != "") || (previous != nil && previous.ControlPolicy != newRaw))
	if candidate.Initialized() {
		// The journal is rewritten and fsynced only when its content changes;
		// recorded_at_ms alone is not a change.
		if !sameDevicePolicy(h.journalOnDisk, policy) {
			if err := h.writePolicyState(h.cfg.PolicyState+controlPolicyJournalSuffix, policy); err != nil {
				h.journalOnDisk = nil
				return policyUpdate{}, err
			}
			h.journalOnDisk = cloneDevicePolicy(policy)
		}
		h.controlGuard, h.controlRaw = candidate, newRaw
	}
	if h.cfg.PolicyState != "" && (changed || !wasSaved) {
		if err := h.writePolicyState(h.cfg.PolicyState, policy); err != nil {
			h.mu.Lock()
			h.policySaved = false
			h.mu.Unlock()
			return policyUpdate{}, err
		}
	}
	h.mu.Lock()
	h.policy, h.policySaved = cloneDevicePolicy(policy), true
	if !sameBaseDevicePolicy(previous, policy) {
		h.receiptVersion, h.receiptTried = 0, 0
	}
	h.mu.Unlock()
	h.controlNotifyPending = false
	return policyUpdate{policy: policy, changed: changed, roleChanged: roleChanged, controlErr: controlErr}, nil
}

// verifyControlCandidate checks one signed snapshot against a copy of the
// guard. A timestamp-only re-sign is equivalent; it keeps the already verified
// bytes and avoids emitting a large role event on every normal renewal.
func (h *HostAgent) verifyControlCandidate(candidate acl.ControlPolicyGuard, raw, encoded string, baseless bool) (acl.ControlPolicyGuard, string, error) {
	if h.cfg.PolicyState == "" {
		return candidate, raw, errors.New("control policy requires a durable policy-state path")
	}
	verified, err := h.verifyControlPolicy(encoded)
	if err != nil {
		return candidate, raw, err
	}
	before := candidate.Snapshot()
	if err := candidate.Apply(verified); err != nil {
		return candidate, raw, err
	}
	if before.Serial != verified.Serial || before.KeyID != verified.KeyID || raw == "" {
		raw = encoded
	}
	if baseless {
		if len(verified.Scopes) == 0 {
			return candidate, raw, errors.New("control policy lacks a managed base statement")
		}
		for _, scope := range verified.Scopes {
			if scope.PermissionCeiling != 0 || scope.Disabled != acl.ControlPolicyKnownPermissions {
				return candidate, raw, errors.New("usable control policy lacks a managed base statement")
			}
		}
	}
	return candidate, raw, nil
}

func (h *HostAgent) controlPollSerial() uint64 {
	h.policyMu.Lock()
	defer h.policyMu.Unlock()
	h.mu.Lock()
	saved := h.policySaved
	h.mu.Unlock()
	if !saved || h.controlNotifyPending {
		return 0
	}
	return h.controlGuard.Snapshot().Serial
}

func (h *HostAgent) applyControlEventsResult(result hostEventsResult, complete bool) error {
	if result.ControlPolicyUnavailable {
		return errors.New("control policy is unavailable; retained the known state")
	}
	if result.ControlPolicy == "" {
		if complete {
			h.policyMu.Lock()
			known := h.controlGuard.Initialized()
			h.policyMu.Unlock()
			if known {
				return errors.New("event snapshot omitted the known control policy")
			}
		}
		return nil
	}
	update, err := h.updatePolicy(result.DevicePolicy, result.ControlPolicy, true)
	if err != nil {
		return err
	}
	if update.roleChanged && h.cfg.OnRevoke != nil {
		h.cfg.OnRevoke(RevokeEvent{Kind: "control_policy", Policy: cloneDevicePolicy(update.policy)})
	}
	if update.changed {
		h.maybeReportPolicyReceipt(update.policy)
		h.reportInfo()
	}
	return update.controlErr
}

func (h *HostAgent) applyHostEventsResult(result hostEventsResult, complete bool) error {
	err := h.applyControlEventsResult(result, complete)
	// Independent key revocations survive a role-signing/storage failure.
	for _, event := range result.Events {
		h.applyHostEvent(event)
	}
	return err
}
