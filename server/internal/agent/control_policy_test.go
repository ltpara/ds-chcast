package agent

import (
	"bytes"
	"context"
	"encoding/base64"
	"encoding/json"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"testing"
	"time"

	"github.com/ltpara/ds-chcast/server/internal/acl"
	"github.com/ltpara/ds-chcast/server/internal/controlrole"
	"github.com/ltpara/ds-chcast/server/internal/testutil"
)

func agentControlIssuer(t *testing.T) *acl.Issuer {
	t.Helper()
	seed := make([]byte, 32)
	for index := range seed {
		seed[index] = byte(index)
	}
	issuer, err := acl.NewIssuer("chast.example", "kid-2026-11", seed)
	if err != nil {
		t.Fatal(err)
	}
	return issuer
}

func agentControlPolicy(serial uint64) acl.ControlPolicy {
	scope := acl.ControlPolicyScope{Subject: "alice", Enabled: 4, Disabled: 1, PermissionCeiling: 6}
	for index := range scope.Revision {
		scope.Revision[index] = byte(0x80 + index)
	}
	return acl.ControlPolicy{HostID: "devbox", Serial: serial, IssuedAt: time.Now().Unix(), Scopes: []acl.ControlPolicyScope{scope}}
}

func signedAgentControlPolicy(t *testing.T, issuer *acl.Issuer, policy acl.ControlPolicy) string {
	t.Helper()
	signed, err := issuer.SignControlPolicy(policy)
	if err != nil {
		t.Fatal(err)
	}
	return base64.RawURLEncoding.EncodeToString(signed)
}

func controlHostAgent(t *testing.T, issuer *acl.Issuer, path string) *HostAgent {
	t.Helper()
	h, _ := testHostAgent(t)
	h.cfg.PolicyState = path
	h.cfg.AccessIssuer = issuer.Name()
	h.cfg.AccessKeys = map[string]string{issuer.KeyID(): issuer.PublicKeyText()}
	return h
}

func TestControlPolicyAgentVerificationAndPreservation(t *testing.T) {
	issuer := agentControlIssuer(t)
	path := filepath.Join(t.TempDir(), "policy.json")
	h := controlHostAgent(t, issuer, path)
	events := 0
	h.cfg.OnRevoke = func(event RevokeEvent) {
		if event.Kind != "control_policy" {
			t.Fatalf("role update emitted a base-policy revocation: %+v", event)
		}
		stored, _, err := loadPolicyState(path)
		if err != nil || stored == nil || event.Policy == nil || stored.ControlPolicy != event.Policy.ControlPolicy {
			t.Fatal("role application notification preceded exact marker persistence")
		}
		events++
	}
	base := &DevicePolicy{Mode: "open", PolicyVersion: 2}
	first := agentControlPolicy(7)
	encoded := signedAgentControlPolicy(t, issuer, first)
	if err := h.applyRegistration(registerResult{DevicePolicy: base, ControlPolicy: encoded}); err != nil {
		t.Fatal(err)
	}
	journal, exists, err := loadPolicyState(path + controlPolicyJournalSuffix)
	if err != nil || !exists || journal == nil || journal.ControlPolicy != encoded || events != 1 {
		t.Fatal("verified role policy was not journaled and then notified")
	}
	first.IssuedAt++
	if err := h.applyRegistration(registerResult{DevicePolicy: base, ControlPolicy: signedAgentControlPolicy(t, issuer, first)}); err != nil {
		t.Fatal(err)
	}
	if events != 1 || h.Info().Policy.ControlPolicy != encoded {
		t.Fatal("timestamp-only re-sign repeated the role event or rewrote its authoritative bytes")
	}
	beforeMarker, _ := os.ReadFile(path)
	beforeJournal, _ := os.ReadFile(path + controlPolicyJournalSuffix)
	badSignature, _ := base64.RawURLEncoding.DecodeString(encoded)
	badSignature[len(badSignature)-1] ^= 1
	rollback := agentControlPolicy(6)
	conflict := agentControlPolicy(7)
	conflict.Scopes[0].Revision[0] ^= 1
	omitted := agentControlPolicy(8)
	omitted.Scopes = nil
	foreign := agentControlPolicy(8)
	foreign.HostID = "otherbox"
	for name, bad := range map[string]string{
		"signature":             base64.RawURLEncoding.EncodeToString(badSignature),
		"rollback":              signedAgentControlPolicy(t, issuer, rollback),
		"same serial conflict":  signedAgentControlPolicy(t, issuer, conflict),
		"omitted tombstone":     signedAgentControlPolicy(t, issuer, omitted),
		"foreign host":          signedAgentControlPolicy(t, issuer, foreign),
		"noncanonical encoding": encoded[:10] + "\n" + encoded[10:],
	} {
		if err := h.applyRegistration(registerResult{DevicePolicy: base, ControlPolicy: bad}); err == nil {
			t.Fatalf("accepted %s", name)
		}
		marker, _ := os.ReadFile(path)
		current, _ := os.ReadFile(path + controlPolicyJournalSuffix)
		if !bytes.Equal(marker, beforeMarker) || !bytes.Equal(current, beforeJournal) || events != 1 {
			t.Fatalf("%s advanced durable state or emitted application", name)
		}
	}
	if err := h.applyRegistration(registerResult{DevicePolicy: base}); err == nil {
		t.Fatal("complete registration silently erased a known control policy")
	}
	// An ordinary pushed base policy has no role field. Preserve the signed
	// role gate, including when the server asks to remove the base policy.
	h.cfg.OnRevoke = nil
	managed := true
	h.applyHostEvent(hostEvent{Kind: "policy", Managed: &managed, Mode: "restricted", PolicyVersion: 3})
	stored, _, err := loadPolicyState(path)
	if err != nil || stored.ControlPolicy != encoded || stored.PolicyVersion != 3 {
		t.Fatal("base-policy push erased control policy")
	}
	h.applyHostEvent(hostEvent{Kind: "policy", Managed: boolPointer(false)})
	stored, _, err = loadPolicyState(path)
	if err != nil || stored == nil || stored.ControlPolicy != encoded {
		t.Fatal("base-policy removal restored unmanaged fallback for a known role host")
	}
	newPolicy := agentControlPolicy(8)
	newPolicy.Scopes[0].Revision[0] ^= 1
	if err := h.applyRegistration(registerResult{DevicePolicy: &DevicePolicy{Mode: "restricted", PolicyVersion: 3}, ControlPolicy: signedAgentControlPolicy(t, issuer, newPolicy)}); err != nil {
		t.Fatal(err)
	}
	if h.controlGuard.Snapshot().Serial != 8 {
		t.Fatal("rejected input poisoned the high water and blocked a valid next snapshot")
	}
}

func TestControlPolicyAgentNeedsPinsAndDurability(t *testing.T) {
	issuer := agentControlIssuer(t)
	encoded := signedAgentControlPolicy(t, issuer, agentControlPolicy(7))
	h, _ := testHostAgent(t)
	h.cfg.PolicyState = filepath.Join(t.TempDir(), "policy.json")
	if err := h.applyRegistration(registerResult{DevicePolicy: &DevicePolicy{Mode: "open", PolicyVersion: 2}, ControlPolicy: encoded}); err == nil {
		t.Fatal("registration installed its own unpinned role trust")
	}
	h2 := controlHostAgent(t, issuer, "")
	if err := h2.applyRegistration(registerResult{DevicePolicy: &DevicePolicy{Mode: "open", PolicyVersion: 2}, ControlPolicy: encoded}); err == nil {
		t.Fatal("role policy accepted without durable state")
	}
}

func TestControlPolicyAgentRestartRepairAndNoUntrustedSerial(t *testing.T) {
	issuer := agentControlIssuer(t)
	path := filepath.Join(t.TempDir(), "policy.json")
	h := controlHostAgent(t, issuer, path)
	old := signedAgentControlPolicy(t, issuer, agentControlPolicy(7))
	newerPolicy := agentControlPolicy(8)
	newerPolicy.Scopes[0].Revision[0] ^= 1
	newer := signedAgentControlPolicy(t, issuer, newerPolicy)
	base := &DevicePolicy{Mode: "open", PolicyVersion: 2}
	if err := h.applyRegistration(registerResult{DevicePolicy: base, ControlPolicy: old}); err != nil {
		t.Fatal(err)
	}
	if err := h.applyRegistration(registerResult{DevicePolicy: base, ControlPolicy: newer}); err != nil {
		t.Fatal(err)
	}
	if err := savePolicyState(path, &DevicePolicy{Mode: "open", PolicyVersion: 2, ControlPolicy: old}, time.Now()); err != nil {
		t.Fatal(err)
	}
	restarted := controlHostAgent(t, issuer, path)
	if err := restarted.restorePolicyState(); err != nil {
		t.Fatal(err)
	}
	if restarted.controlGuard.Snapshot().Serial != 8 || restarted.Info().Policy.ControlPolicy != newer {
		t.Fatal("restart trusted the older marker over its signed journal")
	}
	if err := restarted.applyRegistration(registerResult{DevicePolicy: base, ControlPolicy: old}); err == nil {
		t.Fatal("restart accepted a rollback")
	}
	badMarkerSignature, _ := base64.RawURLEncoding.DecodeString(newer)
	badMarkerSignature[len(badMarkerSignature)-1] ^= 1
	for _, body := range []string{`not json`, `{"managed":false}`,
		`{"managed":true,"mode":"open","policy_version":2,"control_policy":"` + base64.RawURLEncoding.EncodeToString(badMarkerSignature) + `"}`} {
		if err := os.WriteFile(path, []byte(body), 0600); err != nil {
			t.Fatal(err)
		}
		repair := controlHostAgent(t, issuer, path)
		if err := repair.restorePolicyState(); err != nil || repair.Info().Policy.ControlPolicy != newer {
			t.Fatalf("journal did not repair marker: %v", err)
		}
	}
	data, _ := os.ReadFile(path + controlPolicyJournalSuffix)
	var fields map[string]any
	if err := json.Unmarshal(data, &fields); err != nil {
		t.Fatal(err)
	}
	fields["serial"] = "9223372036854775807"
	data, _ = json.Marshal(fields)
	if err := os.WriteFile(path+controlPolicyJournalSuffix, data, 0600); err != nil {
		t.Fatal(err)
	}
	metadata := controlHostAgent(t, issuer, path)
	if err := metadata.restorePolicyState(); err != nil || metadata.controlGuard.Snapshot().Serial != 8 {
		t.Fatal("untrusted numeric journal metadata promoted the high water")
	}
	badJournal := &DevicePolicy{Mode: "open", PolicyVersion: 2, ControlPolicy: base64.RawURLEncoding.EncodeToString(badMarkerSignature)}
	if err := savePolicyState(path+controlPolicyJournalSuffix, badJournal, time.Now()); err != nil {
		t.Fatal(err)
	}
	corrupt := controlHostAgent(t, issuer, path)
	if err := corrupt.restorePolicyState(); err == nil || corrupt.controlGuard.Initialized() {
		t.Fatal("a forged journal promoted a trusted high water")
	}
	if err := os.Remove(path + controlPolicyJournalSuffix); err != nil {
		t.Fatal(err)
	}
	missing := controlHostAgent(t, issuer, path)
	if err := missing.restorePolicyState(); err == nil {
		t.Fatal("missing journal silently bootstrapped a known role marker")
	}
}

func TestControlPolicyJournalCommitSurvivesMarkerWriteFailure(t *testing.T) {
	issuer := agentControlIssuer(t)
	path := filepath.Join(t.TempDir(), "policy.json")
	h := controlHostAgent(t, issuer, path)
	events := 0
	h.cfg.OnRevoke = func(RevokeEvent) { events++ }
	h.policyWrite = func(target string, policy *DevicePolicy, now time.Time) error {
		err := savePolicyState(target, policy, now)
		if err == nil && strings.HasSuffix(target, controlPolicyJournalSuffix) {
			err = os.Mkdir(path, 0700)
		}
		return err
	}
	encoded := signedAgentControlPolicy(t, issuer, agentControlPolicy(8))
	if err := h.applyRegistration(registerResult{DevicePolicy: &DevicePolicy{Mode: "open", PolicyVersion: 2}, ControlPolicy: encoded}); err == nil {
		t.Fatal("marker replacement against a real directory did not fail")
	}
	if h.policySaved || events != 0 || h.controlGuard.Snapshot().Serial != 8 {
		t.Fatal("failed marker claimed application or discarded the committed journal")
	}
	if err := os.Remove(path); err != nil {
		t.Fatal(err)
	} // only the empty test-owned blocker directory
	restarted := controlHostAgent(t, issuer, path)
	if err := restarted.restorePolicyState(); err != nil || restarted.Info().Policy.ControlPolicy != encoded {
		t.Fatalf("restart did not recover journal-first commit: %v", err)
	}
}

func TestControlPolicyWriterProcess(t *testing.T) {
	path := os.Getenv("CHAST_TEST_CONTROL_POLICY_LOCK_PATH")
	if path == "" {
		return
	}
	issuer := agentControlIssuer(t)
	h := controlHostAgent(t, issuer, path)
	err := h.applyRegistration(registerResult{DevicePolicy: &DevicePolicy{Mode: "open", PolicyVersion: 2}, ControlPolicy: signedAgentControlPolicy(t, issuer, agentControlPolicy(8))})
	if err == nil {
		t.Fatal("a second process replaced state while the first writer held its lock")
	}
}

func TestControlPolicyWriterLockAndStaleSecondAgent(t *testing.T) {
	issuer := agentControlIssuer(t)
	path := filepath.Join(t.TempDir(), "policy.json")
	first := controlHostAgent(t, issuer, path)
	old := signedAgentControlPolicy(t, issuer, agentControlPolicy(7))
	base := &DevicePolicy{Mode: "open", PolicyVersion: 2}
	if err := first.applyRegistration(registerResult{DevicePolicy: base, ControlPolicy: old}); err != nil {
		t.Fatal(err)
	}
	second := controlHostAgent(t, issuer, path)
	if err := second.restorePolicyState(); err != nil {
		t.Fatal(err)
	}
	unlock, err := first.policyFileLock()
	if err != nil {
		t.Fatal(err)
	}
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	child := exec.CommandContext(ctx, os.Args[0], "-test.run=^TestControlPolicyWriterProcess$", "-test.count=1")
	child.Env = append(os.Environ(), "CHAST_TEST_CONTROL_POLICY_LOCK_PATH="+path)
	output, err := child.CombinedOutput()
	unlock()
	if err != nil {
		t.Fatalf("writer lock subprocess: %v %s", err, output)
	}
	newer := agentControlPolicy(8)
	newer.Scopes[0].Revision[0] ^= 1
	if err := first.applyRegistration(registerResult{DevicePolicy: base, ControlPolicy: signedAgentControlPolicy(t, issuer, newer)}); err != nil {
		t.Fatal(err)
	}
	if err := second.applyRegistration(registerResult{DevicePolicy: base, ControlPolicy: old}); err == nil {
		t.Fatal("stale agent overwrote another process's newer durable policy")
	}
	stored, _, err := loadPolicyState(path)
	if err != nil {
		t.Fatal(err)
	}
	verified, err := second.verifyControlPolicy(stored.ControlPolicy)
	if err != nil || verified.Serial != 8 {
		t.Fatal("cross-process policy state moved backwards")
	}
}

func TestControlPolicyActualServerAgentRegistration(t *testing.T) {
	issuer := agentControlIssuer(t)
	s := testutil.StartWith(t, testutil.Options{AccessIssuer: issuer})
	user, err := s.Accounts.CreateUser("alice", "correct horse")
	if err != nil {
		t.Fatal(err)
	}
	if _, err := s.Accounts.SetDevicePolicy("devbox", "open", 0, nil, nil, "root"); err != nil {
		t.Fatal(err)
	}
	role, err := s.Accounts.CreateControlRole("role", "Role", "", "", controlrole.Settings{"input": controlrole.Disable})
	if err != nil {
		t.Fatal(err)
	}
	if _, err := s.Accounts.BindControlRole(role.ID, user.ID, "devbox", role.Revision); err != nil {
		t.Fatal(err)
	}
	path := filepath.Join(t.TempDir(), "policy.json")
	echo := startEcho(t)
	h, err := StartHost(context.Background(), HostConfig{ServerURL: s.URL, ServerKey: testutil.ServerKey, ID: "devbox", Key: "host-secret",
		LocalAddr: echo.LocalAddr().String(), ListenAddr: "127.0.0.1:0", Logger: quietLogger(), PolicyState: path,
		AccessIssuer: issuer.Name(), AccessKeys: map[string]string{issuer.KeyID(): issuer.PublicKeyText()}})
	if err != nil {
		t.Fatal(err)
	}
	defer h.Close()
	stored, exists, err := loadPolicyState(path)
	if err != nil || !exists || stored == nil || stored.ControlPolicy == "" {
		t.Fatal("actual registration did not verify and persist the server role snapshot")
	}
	verified, err := h.verifyControlPolicy(stored.ControlPolicy)
	if err != nil || len(verified.Scopes) != 1 || verified.Scopes[0].Subject != user.ID || verified.Scopes[0].PermissionCeiling&1 != 0 {
		t.Fatal("actual server-to-agent signed policy lost its exact subject or role restriction")
	}
}

func TestControlPolicyEventsRetryWriteAndKeepKeyRevocation(t *testing.T) {
	issuer := agentControlIssuer(t)
	path := filepath.Join(t.TempDir(), "policy.json")
	h := controlHostAgent(t, issuer, path)
	base := &DevicePolicy{Mode: "open", PolicyVersion: 2}
	initial := signedAgentControlPolicy(t, issuer, agentControlPolicy(7))
	roleEvents, keyEvents := 0, 0
	h.cfg.OnRevoke = func(event RevokeEvent) {
		if event.Kind == "revoke" {
			keyEvents++
		} else if event.Kind == "control_policy" {
			roleEvents++
		}
	}
	if err := h.applyRegistration(registerResult{DevicePolicy: base, ControlPolicy: initial}); err != nil {
		t.Fatal(err)
	}
	blocked := false
	h.policyWrite = func(target string, policy *DevicePolicy, now time.Time) error {
		err := savePolicyState(target, policy, now)
		if err == nil && strings.HasSuffix(target, controlPolicyJournalSuffix) && !blocked {
			blocked = true
			if err := os.Rename(path, path+".previous"); err != nil {
				return err
			}
			return os.Mkdir(path, 0700)
		}
		return err
	}
	updated := agentControlPolicy(8)
	updated.Scopes[0].Revision[0] ^= 1
	result := hostEventsResult{DevicePolicy: base, ControlPolicy: signedAgentControlPolicy(t, issuer, updated), Events: []hostEvent{{Kind: "revoke", Kid: "retired"}}}
	if err := h.applyHostEventsResult(result, true); err == nil {
		t.Fatal("actual marker write failure was ignored")
	}
	if keyEvents != 1 || roleEvents != 1 || h.controlPollSerial() != 0 {
		t.Fatal("failed policy consumed the delivery cursor or lost the independent revocation")
	}
	if err := os.Remove(path); err != nil {
		t.Fatal(err)
	} // empty test-owned blocker
	h.policyWrite = nil
	result.Events = nil
	if err := h.applyHostEventsResult(result, true); err != nil {
		t.Fatal(err)
	}
	if roleEvents != 2 || h.controlPollSerial() != 8 {
		t.Fatal("journal repair lost the pending native notification")
	}
	if err := h.applyHostEventsResult(hostEventsResult{ControlPolicyUnavailable: true, Events: []hostEvent{{Kind: "revoke", Kid: "another"}}}, true); err == nil || keyEvents != 2 {
		t.Fatal("unavailable signer suppressed key revocation")
	}
}

func TestControlPolicyActualAgentReceivesDurableChange(t *testing.T) {
	issuer := agentControlIssuer(t)
	s := testutil.StartWith(t, testutil.Options{AccessIssuer: issuer})
	user, err := s.Accounts.CreateUser("root", "correct horse")
	if err != nil {
		t.Fatal(err)
	}
	if _, err := s.Accounts.SetDevicePolicy("devbox", "open", 0, nil, nil, "root"); err != nil {
		t.Fatal(err)
	}
	role, err := s.Accounts.CreateControlRole("role", "Role", "", "", nil)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := s.Accounts.BindControlRole(role.ID, user.ID, "devbox", role.Revision); err != nil {
		t.Fatal(err)
	}
	changes := make(chan RevokeEvent, 8)
	echo := startEcho(t)
	h, err := StartHost(context.Background(), HostConfig{ServerURL: s.URL, ServerKey: testutil.ServerKey, ID: "devbox", Key: "host-secret",
		LocalAddr: echo.LocalAddr().String(), ListenAddr: "127.0.0.1:0", Logger: quietLogger(), PolicyState: filepath.Join(t.TempDir(), "policy.json"),
		AccessIssuer: issuer.Name(), AccessKeys: map[string]string{issuer.KeyID(): issuer.PublicKeyText()}, OnRevoke: func(event RevokeEvent) { changes <- event }})
	if err != nil {
		t.Fatal(err)
	}
	defer h.Close()
	<-changes // initial persisted registration
	start := time.Now()
	if _, err := s.Accounts.UpdateControlRole(role.ID, role.Name, "", "", controlrole.Settings{"file_transfer": controlrole.Disable}, role.Revision); err != nil {
		t.Fatal(err)
	}
	select {
	case event := <-changes:
		if time.Since(start) >= 4*time.Second {
			t.Fatal("role update only arrived through the later registration refresh")
		}
		policy, err := h.verifyControlPolicy(event.Policy.ControlPolicy)
		if err != nil || policy.Scopes[0].PermissionCeiling&8 != 0 {
			t.Fatal("actual agent event did not carry the committed role restriction")
		}
	case <-time.After(4 * time.Second):
		t.Fatal("durable role change was not delivered between registrations")
	}
}

func agentPinKey(t *testing.T, fill byte) string {
	t.Helper()
	seed := bytes.Repeat([]byte{fill}, 32)
	issuer, err := acl.NewIssuer("chast.example", "unused", seed)
	if err != nil {
		t.Fatal(err)
	}
	return issuer.PublicKeyText()
}

func TestParseAccessPinsMatchesNativePinSet(t *testing.T) {
	var nine []string
	for index := 0; index < MaxAccessPins; index++ {
		nine = append(nine, "kid-"+strconv.Itoa(index)+":"+agentPinKey(t, byte(index+1)))
	}
	pins, err := ParseAccessPins(nine)
	if err != nil || len(pins) != MaxAccessPins {
		t.Fatalf("native primary plus eight rotation pins were refused: %v", err)
	}
	if _, err := ParseAccessPins(append(nine, "kid-9:"+agentPinKey(t, 10))); err == nil {
		t.Fatal("a tenth distinct pin was accepted")
	}
	key := agentPinKey(t, 1)
	pins, err = ParseAccessPins([]string{" primary : " + key + " ", "primary:" + key})
	if err != nil || len(pins) != 1 || pins["primary"] != key {
		t.Fatalf("a trimmed, identical repeated pin was not tolerated: %v %v", pins, err)
	}
	for name, values := range map[string][]string{
		"conflicting kid": {"primary:" + key, "primary:" + agentPinKey(t, 2)},
		"empty kid":       {" :" + key},
		"empty key":       {"primary: "},
		"no separator":    {"primary"},
	} {
		if _, err := ParseAccessPins(values); err == nil {
			t.Fatalf("%s was accepted", name)
		}
	}
}

func TestControlPolicyVerifierAcceptsNativePinSet(t *testing.T) {
	issuer := agentControlIssuer(t)
	keys := map[string]string{" " + issuer.KeyID() + " ": issuer.PublicKeyText() + " "}
	for index := 1; index < MaxAccessPins; index++ {
		keys["rotation-"+strconv.Itoa(index)] = agentPinKey(t, byte(index))
	}
	verifier, err := newControlPolicyVerifier(HostConfig{ID: "devbox", AccessIssuer: " " + issuer.Name() + " ", AccessKeys: keys})
	if err != nil || verifier == nil {
		t.Fatalf("nine trimmed pins were refused: %v", err)
	}
	signed, err := issuer.SignControlPolicy(agentControlPolicy(7))
	if err != nil {
		t.Fatal(err)
	}
	if _, err := verifier.VerifyControlPolicy(signed, "devbox"); err != nil {
		t.Fatalf("trimmed pin did not verify its policy: %v", err)
	}
	keys["rotation-9"] = agentPinKey(t, 9)
	for name, cfg := range map[string]HostConfig{
		"ten pins":           {ID: "devbox", AccessIssuer: issuer.Name(), AccessKeys: keys},
		"issuer without key": {ID: "devbox", AccessIssuer: issuer.Name()},
		"key without issuer": {ID: "devbox", AccessKeys: map[string]string{issuer.KeyID(): issuer.PublicKeyText()}},
		"conflict after trim": {ID: "devbox", AccessIssuer: issuer.Name(), AccessKeys: map[string]string{
			issuer.KeyID(): issuer.PublicKeyText(), issuer.KeyID() + " ": agentPinKey(t, 3)}},
	} {
		if _, err := newControlPolicyVerifier(cfg); err == nil {
			t.Fatalf("%s was accepted", name)
		}
	}
	if _, err := newControlPolicyVerifier(HostConfig{ID: "devbox", AccessIssuer: issuer.Name(), AccessKeys: map[string]string{
		issuer.KeyID(): issuer.PublicKeyText(), issuer.KeyID() + " ": issuer.PublicKeyText()}}); err != nil {
		t.Fatalf("an identical repeated pin was refused: %v", err)
	}
}

func TestRegistrationAppliesNetworkWhenControlPolicyFails(t *testing.T) {
	issuer := agentControlIssuer(t)
	other, err := acl.NewIssuer(issuer.Name(), issuer.KeyID(), bytes.Repeat([]byte{7}, 32))
	if err != nil {
		t.Fatal(err)
	}
	forged := signedAgentControlPolicy(t, other, agentControlPolicy(7))
	base := &DevicePolicy{Mode: "restricted", PolicyVersion: 3}
	for name, h := range map[string]*HostAgent{
		"verification failure": controlHostAgent(t, issuer, filepath.Join(t.TempDir(), "policy.json")),
		"no pins":              controlHostAgent(t, issuer, filepath.Join(t.TempDir(), "policy.json")),
		"bad pins":             controlHostAgent(t, issuer, filepath.Join(t.TempDir(), "policy.json")),
	} {
		switch name {
		case "no pins":
			h.cfg.AccessIssuer, h.cfg.AccessKeys = "", nil
		case "bad pins":
			h.cfg.AccessKeys = nil
		}
		roleEvents := 0
		h.cfg.OnRevoke = func(RevokeEvent) { roleEvents++ }
		err := h.applyRegistration(registerResult{Relay: "127.0.0.1:41000", ExpiresInSec: 60,
			ControlEventsVersion: 2, DevicePolicy: base, ControlPolicy: forged})
		if err == nil {
			t.Fatalf("%s: unusable control policy was reported as applied", name)
		}
		if h.Info().Relay != "127.0.0.1:41000" || h.refresh != 30*time.Second {
			t.Fatalf("%s: control policy failure skipped the network configuration", name)
		}
		stored, _, err := loadPolicyState(h.cfg.PolicyState)
		if err != nil || stored == nil || stored.Mode != "restricted" || stored.PolicyVersion != 3 || stored.ControlPolicy != "" {
			t.Fatalf("%s: base device policy was not persisted beside the failed role policy: %+v %v", name, stored, err)
		}
		if _, err := os.Stat(h.cfg.PolicyState + controlPolicyJournalSuffix); !os.IsNotExist(err) {
			t.Fatalf("%s: an unverified role policy reached the journal", name)
		}
		if roleEvents != 0 {
			t.Fatalf("%s: an unverified role policy notified the native host", name)
		}
		if name != "verification failure" && h.controlEventsV2 {
			t.Fatalf("%s: role events were requested without trusted pins", name)
		}
	}
}

func TestRegistrationAppliesNetworkWhenPolicyStorageFails(t *testing.T) {
	issuer := agentControlIssuer(t)
	path := filepath.Join(t.TempDir(), "policy.json")
	h := controlHostAgent(t, issuer, path)
	unlock, err := acquirePolicyStateLock(path)
	if err != nil {
		t.Fatal(err)
	}
	err = h.applyRegistration(registerResult{Relay: "127.0.0.1:41000", DevicePolicy: &DevicePolicy{Mode: "open", PolicyVersion: 2},
		ControlPolicy: signedAgentControlPolicy(t, issuer, agentControlPolicy(7))})
	unlock()
	if err == nil || h.policySaved {
		t.Fatal("a held writer lock was reported as a persisted policy")
	}
	if h.Info().Relay != "127.0.0.1:41000" {
		t.Fatal("a policy storage failure skipped the network configuration")
	}
	if err := h.applyRegistration(registerResult{Relay: "127.0.0.1:41000", DevicePolicy: &DevicePolicy{Mode: "open", PolicyVersion: 2},
		ControlPolicy: signedAgentControlPolicy(t, issuer, agentControlPolicy(7))}); err != nil || !h.policySaved {
		t.Fatalf("the next registration did not retry the policy: %v", err)
	}
}

func TestUntrustedAgentKeepsKnownRolePolicyAndBaseUpdates(t *testing.T) {
	issuer := agentControlIssuer(t)
	path := filepath.Join(t.TempDir(), "policy.json")
	trusted := controlHostAgent(t, issuer, path)
	encoded := signedAgentControlPolicy(t, issuer, agentControlPolicy(7))
	if err := trusted.applyRegistration(registerResult{DevicePolicy: &DevicePolicy{Mode: "open", PolicyVersion: 2}, ControlPolicy: encoded}); err != nil {
		t.Fatal(err)
	}
	journal, _ := os.ReadFile(path + controlPolicyJournalSuffix)
	untrusted := controlHostAgent(t, issuer, path)
	untrusted.cfg.AccessKeys = nil
	if err := untrusted.restorePolicyState(); err != nil {
		t.Fatalf("a journal from an earlier trust configuration stopped the agent: %v", err)
	}
	roleEvents := 0
	untrusted.cfg.OnRevoke = func(RevokeEvent) { roleEvents++ }
	newer := agentControlPolicy(8)
	newer.Scopes[0].Revision[0] ^= 1
	if err := untrusted.applyRegistration(registerResult{DevicePolicy: &DevicePolicy{Mode: "restricted", PolicyVersion: 3},
		ControlPolicy: signedAgentControlPolicy(t, issuer, newer)}); err == nil {
		t.Fatal("an unverifiable role policy was reported as applied")
	}
	stored, _, err := loadPolicyState(path)
	if err != nil || stored == nil || stored.PolicyVersion != 3 || stored.ControlPolicy != encoded {
		t.Fatalf("untrusted agent blocked the base policy or changed the signed role bytes: %+v %v", stored, err)
	}
	if current, _ := os.ReadFile(path + controlPolicyJournalSuffix); !bytes.Equal(current, journal) || roleEvents != 0 {
		t.Fatal("untrusted agent rewrote the journal or notified an unverified role policy")
	}
	untrusted.applyHostEvent(hostEvent{Kind: "policy", Managed: boolPointer(false)})
	if stored, _, err := loadPolicyState(path); err != nil || stored == nil || stored.ControlPolicy != encoded {
		t.Fatal("base-policy removal dropped a role gate the agent cannot judge")
	}
}

// The server leaves control_policy out of a registration when it cannot sign
// the role snapshot. A restarted host that already holds role state must keep
// it, still apply the base policy and keep running.
func TestRestartedAgentKeepsRoleStateWhenRegistrationOmitsIt(t *testing.T) {
	issuer := agentControlIssuer(t)
	path := filepath.Join(t.TempDir(), "policy.json")
	first := controlHostAgent(t, issuer, path)
	encoded := signedAgentControlPolicy(t, issuer, agentControlPolicy(7))
	if err := first.applyRegistration(registerResult{DevicePolicy: &DevicePolicy{Mode: "open", PolicyVersion: 2}, ControlPolicy: encoded}); err != nil {
		t.Fatal(err)
	}
	journal, _ := os.ReadFile(path + controlPolicyJournalSuffix)

	restarted := controlHostAgent(t, issuer, path)
	if err := restarted.restorePolicyState(); err != nil {
		t.Fatal(err)
	}
	err := restarted.applyRegistration(registerResult{Relay: "127.0.0.1:41000",
		DevicePolicy: &DevicePolicy{Mode: "restricted", PolicyVersion: 3}})
	if err == nil {
		t.Fatal("a registration without the known role policy was reported as fully applied")
	}
	if restarted.Info().Relay != "127.0.0.1:41000" {
		t.Fatal("a missing role policy skipped the network configuration")
	}
	stored, _, err := loadPolicyState(path)
	if err != nil || stored == nil || stored.PolicyVersion != 3 || stored.Mode != "restricted" || stored.ControlPolicy != encoded {
		t.Fatalf("the base policy was blocked or the role state was dropped: %+v %v", stored, err)
	}
	current, _ := os.ReadFile(path + controlPolicyJournalSuffix)
	var before, after DevicePolicy
	if json.Unmarshal(journal, &before) != nil || json.Unmarshal(current, &after) != nil || after.ControlPolicy != before.ControlPolicy {
		t.Fatal("the journal lost the known role policy")
	}
}

func TestControlPolicyJournalSkipsUnchangedRewrite(t *testing.T) {
	issuer := agentControlIssuer(t)
	path := filepath.Join(t.TempDir(), "policy.json")
	h := controlHostAgent(t, issuer, path)
	journalWrites := 0
	h.policyWrite = func(target string, policy *DevicePolicy, now time.Time) error {
		if strings.HasSuffix(target, controlPolicyJournalSuffix) {
			journalWrites++
		}
		return savePolicyState(target, policy, now)
	}
	base := &DevicePolicy{Mode: "open", PolicyVersion: 2}
	policy := agentControlPolicy(7)
	reg := registerResult{DevicePolicy: base, ControlPolicy: signedAgentControlPolicy(t, issuer, policy)}
	if err := h.applyRegistration(reg); err != nil || journalWrites != 1 {
		t.Fatalf("first role policy was not journaled once: %v %d", err, journalWrites)
	}
	before, _ := os.ReadFile(path + controlPolicyJournalSuffix)
	policy.IssuedAt++
	for _, again := range []registerResult{reg, {DevicePolicy: base, ControlPolicy: signedAgentControlPolicy(t, issuer, policy)}} {
		if err := h.applyRegistration(again); err != nil {
			t.Fatal(err)
		}
	}
	h.applyHostEvent(hostEvent{Kind: "policy", Managed: boolPointer(true), Mode: "open", PolicyVersion: 2})
	if after, _ := os.ReadFile(path + controlPolicyJournalSuffix); journalWrites != 1 || !bytes.Equal(before, after) {
		t.Fatalf("an unchanged role policy rewrote the journal %d times", journalWrites-1)
	}
	if err := h.applyRegistration(registerResult{DevicePolicy: &DevicePolicy{Mode: "open", PolicyVersion: 3}, ControlPolicy: reg.ControlPolicy}); err != nil || journalWrites != 2 {
		t.Fatalf("a changed base policy did not update the journal: %v %d", err, journalWrites)
	}
}

func TestStartHostSurvivesControlTrustMisconfiguration(t *testing.T) {
	issuer := agentControlIssuer(t)
	s := testutil.StartWith(t, testutil.Options{AccessIssuer: issuer})
	user, err := s.Accounts.CreateUser("alice", "correct horse")
	if err != nil {
		t.Fatal(err)
	}
	if _, err := s.Accounts.SetDevicePolicy("devbox", "open", 0, nil, nil, "root"); err != nil {
		t.Fatal(err)
	}
	role, err := s.Accounts.CreateControlRole("role", "Role", "", "", nil)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := s.Accounts.BindControlRole(role.ID, user.ID, "devbox", role.Revision); err != nil {
		t.Fatal(err)
	}
	wrongKey := agentPinKey(t, 9)
	for name, keys := range map[string]map[string]string{
		"issuer without pins": nil,
		"wrong pinned key":    {issuer.KeyID(): wrongKey},
	} {
		path := filepath.Join(t.TempDir(), "policy.json")
		echo := startEcho(t)
		h, err := StartHost(context.Background(), HostConfig{ServerURL: s.URL, ServerKey: testutil.ServerKey, ID: "devbox", Key: "host-secret",
			LocalAddr: echo.LocalAddr().String(), ListenAddr: "127.0.0.1:0", Logger: quietLogger(), PolicyState: path,
			AccessIssuer: issuer.Name(), AccessKeys: keys})
		if err != nil {
			t.Fatalf("%s stopped the agent: %v", name, err)
		}
		stored, _, err := loadPolicyState(path)
		h.Close()
		if err != nil || stored == nil || stored.Mode != "open" || stored.ControlPolicy != "" {
			t.Fatalf("%s: base policy was not delivered without the role policy: %+v %v", name, stored, err)
		}
	}
}
