package acl

import (
	"bytes"
	"crypto/ed25519"
	"encoding/binary"
	"fmt"
	"slices"
	"sort"
	"strings"
	"unicode/utf8"
)

const (
	MaxControlPolicySubjects             = 512
	MaxControlPolicyBytes                = 128 << 10
	ControlPolicyKnownPermissions uint32 = 0x0000ffbf
)

var controlPolicyDomain = []byte("chast-control-policy-v1\x00")

type ControlPolicyScope struct {
	Subject           string
	Revision          [32]byte
	Enabled           uint32
	Disabled          uint32
	PermissionCeiling uint32
}

// ControlPolicy is a complete, bounded host-specific role policy snapshot.
// Serial orders snapshots, while each subject's Revision identifies its own
// role/binding context. A global serial change alone never revokes a session.
type ControlPolicy struct {
	Issuer   string
	KeyID    string
	HostID   string
	Serial   uint64
	IssuedAt int64
	Scopes   []ControlPolicyScope
}

func controlPolicyText(value string, max int) bool {
	return value != "" && len(value) <= max && strings.Trim(value, " \t\r\n") == value &&
		!strings.ContainsAny(value, "\x00\r\n") && utf8.ValidString(value)
}

func (policy ControlPolicy) validate() error {
	if !controlPolicyText(policy.Issuer, maxIssuer) || !controlPolicyText(policy.KeyID, maxKeyID) || !controlPolicyText(policy.HostID, maxHostID) ||
		policy.Serial == 0 || policy.Serial > 1<<63-1 || policy.IssuedAt <= 0 || len(policy.Scopes) > MaxControlPolicySubjects {
		return fmt.Errorf("%w: control policy identity, serial or size", ErrField)
	}
	previous := ""
	for _, scope := range policy.Scopes {
		if !controlPolicyText(scope.Subject, maxSubject) || scope.Subject <= previous || scope.Revision == [32]byte{} ||
			(scope.Enabled|scope.Disabled|scope.PermissionCeiling)&^ControlPolicyKnownPermissions != 0 ||
			scope.Enabled&scope.Disabled != 0 || scope.PermissionCeiling&scope.Disabled != 0 {
			return fmt.Errorf("%w: control policy scope", ErrField)
		}
		previous = scope.Subject
	}
	return nil
}

func (policy ControlPolicy) Encode() ([]byte, error) {
	policy.Scopes = append([]ControlPolicyScope(nil), policy.Scopes...)
	sort.Slice(policy.Scopes, func(i, j int) bool { return policy.Scopes[i].Subject < policy.Scopes[j].Subject })
	if err := policy.validate(); err != nil {
		return nil, err
	}
	out := []byte{'C', 'R', 'P', '1', AlgorithmEd25519, 0, 0, 0}
	out = appendField(out, policy.Issuer)
	out = appendField(out, policy.KeyID)
	out = appendField(out, policy.HostID)
	out = binary.BigEndian.AppendUint64(out, policy.Serial)
	out = binary.BigEndian.AppendUint64(out, uint64(policy.IssuedAt))
	out = binary.BigEndian.AppendUint16(out, uint16(len(policy.Scopes)))
	for _, scope := range policy.Scopes {
		out = appendField(out, scope.Subject)
		out = append(out, scope.Revision[:]...)
		out = binary.BigEndian.AppendUint32(out, scope.Enabled)
		out = binary.BigEndian.AppendUint32(out, scope.Disabled)
		out = binary.BigEndian.AppendUint32(out, scope.PermissionCeiling)
	}
	if len(out)+ed25519.SignatureSize > MaxControlPolicyBytes {
		return nil, ErrTooLarge
	}
	return out, nil
}

func DecodeControlPolicy(payload []byte) (ControlPolicy, error) {
	if len(payload) < 35 || len(payload)+ed25519.SignatureSize > MaxControlPolicyBytes {
		return ControlPolicy{}, ErrMalformed
	}
	if !bytes.Equal(payload[:4], []byte("CRP1")) || payload[4] != AlgorithmEd25519 || payload[5] != 0 || payload[6] != 0 || payload[7] != 0 {
		return ControlPolicy{}, ErrUnsupported
	}
	r := reader{data: payload, off: 8}
	var policy ControlPolicy
	var err error
	if policy.Issuer, err = r.field(maxIssuer); err != nil {
		return ControlPolicy{}, err
	}
	if policy.KeyID, err = r.field(maxKeyID); err != nil {
		return ControlPolicy{}, err
	}
	if policy.HostID, err = r.field(maxHostID); err != nil {
		return ControlPolicy{}, err
	}
	serial, err := r.i64()
	if err != nil {
		return ControlPolicy{}, err
	}
	policy.Serial = uint64(serial)
	if policy.IssuedAt, err = r.i64(); err != nil {
		return ControlPolicy{}, err
	}
	countBytes, err := r.take(2)
	if err != nil {
		return ControlPolicy{}, err
	}
	count := int(binary.BigEndian.Uint16(countBytes))
	if count > MaxControlPolicySubjects {
		return ControlPolicy{}, ErrTooLarge
	}
	policy.Scopes = make([]ControlPolicyScope, 0, count)
	for i := 0; i < count; i++ {
		var scope ControlPolicyScope
		if scope.Subject, err = r.field(maxSubject); err != nil {
			return ControlPolicy{}, err
		}
		if scope.Revision, err = r.clientKey(); err != nil {
			return ControlPolicy{}, err
		}
		if scope.Enabled, err = r.u32(); err != nil {
			return ControlPolicy{}, err
		}
		if scope.Disabled, err = r.u32(); err != nil {
			return ControlPolicy{}, err
		}
		if scope.PermissionCeiling, err = r.u32(); err != nil {
			return ControlPolicy{}, err
		}
		policy.Scopes = append(policy.Scopes, scope)
	}
	if r.off != len(payload) {
		return ControlPolicy{}, ErrMalformed
	}
	if err := policy.validate(); err != nil {
		return ControlPolicy{}, err
	}
	return policy, nil
}

func (issuer *Issuer) SignControlPolicy(policy ControlPolicy) ([]byte, error) {
	policy.Issuer, policy.KeyID = issuer.name, issuer.kid
	payload, err := policy.Encode()
	if err != nil {
		return nil, err
	}
	message := append(append([]byte(nil), controlPolicyDomain...), payload...)
	return append(payload, ed25519.Sign(issuer.priv, message)...), nil
}

func (verifier *Verifier) VerifyControlPolicy(signed []byte, hostID string) (ControlPolicy, error) {
	if len(signed) < 35+ed25519.SignatureSize || len(signed) > MaxControlPolicyBytes {
		return ControlPolicy{}, ErrMalformed
	}
	payload := signed[:len(signed)-ed25519.SignatureSize]
	policy, err := DecodeControlPolicy(payload)
	if err != nil {
		return ControlPolicy{}, err
	}
	public, ok := verifier.keys[policy.KeyID]
	if !ok {
		return ControlPolicy{}, ErrUnknownKey
	}
	message := append(append([]byte(nil), controlPolicyDomain...), payload...)
	if !ed25519.Verify(public, message, signed[len(payload):]) {
		return ControlPolicy{}, ErrSignature
	}
	if verifier.issuer == "" || policy.Issuer != verifier.issuer {
		return ControlPolicy{}, ErrIssuer
	}
	if hostID == "" || policy.HostID != hostID || verifier.audience != "device:"+hostID {
		return ControlPolicy{}, ErrAudience
	}
	return policy, nil
}

// ControlPolicyGuard accepts already verified complete snapshots. Callers
// serialize access and persist the signed bytes before committing a candidate
// guard. No untrusted JSON serial or timestamp can advance this high water.
type ControlPolicyGuard struct {
	policy ControlPolicy
}

func (guard *ControlPolicyGuard) Initialized() bool { return guard.policy.Serial != 0 }

func (guard *ControlPolicyGuard) Snapshot() ControlPolicy {
	policy := guard.policy
	policy.Scopes = append([]ControlPolicyScope(nil), policy.Scopes...)
	return policy
}

func (guard *ControlPolicyGuard) Apply(verified ControlPolicy) error {
	if err := verified.validate(); err != nil {
		return err
	}
	previous := guard.policy
	if guard.Initialized() && (verified.HostID != previous.HostID || verified.Issuer != previous.Issuer) {
		return fmt.Errorf("%w: control policy deployment changed", ErrAudience)
	}
	if verified.Serial < previous.Serial {
		return fmt.Errorf("%w: control policy serial moved backwards", ErrField)
	}
	if verified.Serial == previous.Serial && !slices.Equal(verified.Scopes, previous.Scopes) {
		return fmt.Errorf("%w: conflicting control policies share a serial", ErrField)
	}
	for _, old := range previous.Scopes {
		index := sort.Search(len(verified.Scopes), func(index int) bool { return verified.Scopes[index].Subject >= old.Subject })
		if index == len(verified.Scopes) || verified.Scopes[index].Subject != old.Subject {
			return fmt.Errorf("%w: control policy omitted a known subject tombstone", ErrField)
		}
	}
	verified.Scopes = append([]ControlPolicyScope(nil), verified.Scopes...)
	guard.policy = verified
	return nil
}
