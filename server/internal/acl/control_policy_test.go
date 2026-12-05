package acl

import (
	"bytes"
	"crypto/ed25519"
	"encoding/hex"
	"encoding/json"
	"errors"
	"os"
	"reflect"
	"testing"
	"time"
)

func roleRevision(first byte) [32]byte {
	var revision [32]byte
	for index := range revision {
		revision[index] = first + byte(index)
	}
	return revision
}

func TestControlPolicyGuardOwnsScopesAndAcceptsEmptyResign(t *testing.T) {
	issuer := testIssuer(t)
	policy := testControlPolicy()
	bytes, err := issuer.SignControlPolicy(policy)
	if err != nil {
		t.Fatal(err)
	}
	verified, err := testVerifier(t).VerifyControlPolicy(bytes, "devbox")
	if err != nil {
		t.Fatal(err)
	}
	var guard ControlPolicyGuard
	if err := guard.Apply(verified); err != nil {
		t.Fatal(err)
	}
	verified.Scopes[0].PermissionCeiling = 0
	copy := guard.Snapshot()
	copy.Scopes[0].PermissionCeiling = 0
	if guard.Snapshot().Scopes[0].PermissionCeiling != 6 {
		t.Fatal("a caller mutated the guard's accepted scopes")
	}
	var empty ControlPolicyGuard
	policy.Scopes = nil
	bytes, err = issuer.SignControlPolicy(policy)
	if err != nil {
		t.Fatal(err)
	}
	verified, err = testVerifier(t).VerifyControlPolicy(bytes, "devbox")
	if err != nil {
		t.Fatal(err)
	}
	if err := empty.Apply(verified); err != nil {
		t.Fatal(err)
	}
	verified.Scopes = []ControlPolicyScope{}
	verified.IssuedAt++
	if err := empty.Apply(verified); err != nil {
		t.Fatalf("equivalent empty re-sign rejected: %v", err)
	}
}

func testControlPolicy() ControlPolicy {
	return ControlPolicy{HostID: "devbox", Serial: 7, IssuedAt: 1794225600, Scopes: []ControlPolicyScope{
		{Subject: "alice", Revision: roleRevision(0x80), Enabled: 4, Disabled: 1, PermissionCeiling: 6},
		{Subject: "bob", Revision: roleRevision(0xa0), Disabled: 8, PermissionCeiling: ControlPolicyKnownPermissions &^ 8},
	}}
}

func TestControlRoleTicketV2AndDomains(t *testing.T) {
	issuer := testIssuer(t)
	ticket := testTicket()
	ticket.ControlRoleRevision = roleRevision(0x80)
	now := time.Unix(ticket.IssuedAt, 0)
	signed, err := issuer.Sign(ticket, now)
	if err != nil {
		t.Fatal(err)
	}
	if signed[0] != ControlRoleFormatVersion {
		t.Fatal("role-bound ticket did not select v2")
	}
	decoded, err := testVerifier(t).Verify(signed, now)
	if err != nil || decoded.ControlRoleRevision != ticket.ControlRoleRevision {
		t.Fatalf("v2 revision binding: %+v %v", decoded, err)
	}
	payload := signed[:len(signed)-ed25519.SignatureSize]
	legacyDomain := append(append([]byte(nil), DomainPrefix...), payload...)
	wrongDomain := append(append([]byte(nil), payload...), ed25519.Sign(issuer.priv, legacyDomain)...)
	if _, err := testVerifier(t).Verify(wrongDomain, now); !errors.Is(err, ErrSignature) {
		t.Fatalf("v2 accepted a v1-domain signature: %v", err)
	}
	legacy := ticket
	legacy.ControlRoleRevision = [32]byte{}
	legacySigned, err := issuer.Sign(legacy, now)
	if err != nil {
		t.Fatal(err)
	}
	if legacySigned[0] != FormatVersion || len(signed) != len(legacySigned)+32 {
		t.Fatal("legacy ticket layout changed")
	}
	zeroRevision := append([]byte(nil), payload...)
	// In the frozen field layout the two permission words end at byte 175.
	for index := 175; index < 207; index++ {
		zeroRevision[index] = 0
	}
	if _, err := Decode(zeroRevision); !errors.Is(err, ErrField) {
		t.Fatalf("v2 accepted an empty revision: %v", err)
	}
}

func TestControlPolicySignatureAndCanonicalScopes(t *testing.T) {
	issuer := testIssuer(t)
	signed, err := issuer.SignControlPolicy(testControlPolicy())
	if err != nil {
		t.Fatal(err)
	}
	policy, err := testVerifier(t).VerifyControlPolicy(signed, "devbox")
	if err != nil {
		t.Fatal(err)
	}
	if policy.Serial != 7 || len(policy.Scopes) != 2 || policy.Scopes[0].Subject != "alice" || policy.Scopes[0].PermissionCeiling != 6 {
		t.Fatalf("policy decode: %+v", policy)
	}
	if _, err := testVerifier(t).VerifyControlPolicy(signed, "other"); err == nil {
		t.Fatal("policy crossed host boundary")
	}
	corrupt := append([]byte(nil), signed...)
	corrupt[len(corrupt)-1] ^= 1
	if _, err := testVerifier(t).VerifyControlPolicy(corrupt, "devbox"); !errors.Is(err, ErrSignature) {
		t.Fatalf("policy signature tampering accepted: %v", err)
	}
	if _, err := testVerifier(t).Verify(signed, time.Unix(1794225600, 0)); err == nil {
		t.Fatal("policy signature was accepted as an access ticket")
	}
	reversed := testControlPolicy()
	reversed.Scopes[0], reversed.Scopes[1] = reversed.Scopes[1], reversed.Scopes[0]
	reversedSigned, err := issuer.SignControlPolicy(reversed)
	if err != nil {
		t.Fatal(err)
	}
	if !bytes.Equal(signed, reversedSigned) {
		t.Fatal("input scope order changed the signed canonical policy")
	}
}

func TestControlPolicyRejectsMalformedScopes(t *testing.T) {
	for _, mutate := range []func(*ControlPolicy){
		func(policy *ControlPolicy) { policy.Serial = 0 },
		func(policy *ControlPolicy) { policy.Scopes[0].Revision = [32]byte{} },
		func(policy *ControlPolicy) { policy.Scopes[0].Enabled = 1 },
		func(policy *ControlPolicy) { policy.Scopes[0].PermissionCeiling = 7 },
		func(policy *ControlPolicy) { policy.Scopes[0].Disabled = 0x40 },
		func(policy *ControlPolicy) { policy.Scopes[1].Subject = "alice" },
	} {
		policy := testControlPolicy()
		mutate(&policy)
		if _, err := testIssuer(t).SignControlPolicy(policy); err == nil {
			t.Fatalf("invalid policy was signed: %+v", policy)
		}
	}
	signed, err := testIssuer(t).SignControlPolicy(testControlPolicy())
	if err != nil {
		t.Fatal(err)
	}
	payload := signed[:len(signed)-64]
	for length := 0; length < len(payload); length++ {
		if _, err := DecodeControlPolicy(payload[:length]); err == nil {
			t.Fatalf("truncated policy accepted at %d", length)
		}
	}
	if _, err := DecodeControlPolicy(append(append([]byte(nil), payload...), 0)); err == nil {
		t.Fatal("policy with trailing data accepted")
	}
}

func TestControlRoleWireVectors(t *testing.T) {
	issuer := testIssuer(t)
	ticket := testTicket()
	ticket.ControlRoleRevision = roleRevision(0x80)
	signedTicket, err := issuer.Sign(ticket, time.Unix(ticket.IssuedAt, 0))
	if err != nil {
		t.Fatal(err)
	}
	signedPolicy, err := issuer.SignControlPolicy(testControlPolicy())
	if err != nil {
		t.Fatal(err)
	}
	vector := map[string]string{"ticket_v2": hex.EncodeToString(signedTicket), "control_policy": hex.EncodeToString(signedPolicy)}
	data, err := os.ReadFile("testdata/control_policy_vectors.json")
	if err != nil {
		t.Fatal(err)
	}
	var frozen map[string]string
	if err := json.Unmarshal(data, &frozen); err != nil {
		t.Fatal(err)
	}
	if !reflect.DeepEqual(vector, frozen) {
		t.Fatal("v2 ticket or CRP1 policy differs from the frozen interoperability vectors")
	}
}
