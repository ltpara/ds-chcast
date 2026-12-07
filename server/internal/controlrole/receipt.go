package controlrole

import (
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"strings"
	"unicode/utf8"
)

// Receipt is the actual native producer's observation, signed separately by
// the registered device. Delivery alone never creates a cleanup receipt.
type Receipt struct {
	Version      uint32            `json:"version"`
	Subject      string            `json:"subject"`
	Revision     string            `json:"revision"`
	PolicySerial uint64            `json:"policy_serial"`
	RuntimeID    string            `json:"runtime_id"`
	Sequence     uint64            `json:"sequence"`
	SourceHead   string            `json:"source_head"`
	State        string            `json:"state"`
	Resources    []ReceiptResource `json:"resources"`
}

type ReceiptResource struct {
	Session        string `json:"session"`
	Revision       string `json:"revision"`
	PolicySerial   uint64 `json:"policy_serial"`
	ID             uint64 `json:"id"`
	Kind           uint32 `json:"kind"`
	State          string `json:"state"`
	EvidenceDigest string `json:"evidence_digest"`
	Error          string `json:"error,omitempty"`
}

func canonicalHex(value string, size int) bool {
	if len(value) != size {
		return false
	}
	for _, c := range value {
		if !(c >= '0' && c <= '9' || c >= 'a' && c <= 'f') {
			return false
		}
	}
	return true
}

func CanonicalReceipt(receipt Receipt) ([]byte, error) {
	invalid := func(why string) ([]byte, error) { return nil, fmt.Errorf("%w: control receipt %s", ErrInvalid, why) }
	if receipt.Version != 1 || receipt.Subject == "" || len(receipt.Subject) > 128 || !utf8.ValidString(receipt.Subject) || strings.ContainsRune(receipt.Subject, 0) ||
		!canonicalHex(receipt.Revision, 64) || !canonicalHex(receipt.RuntimeID, 32) || !canonicalHex(receipt.SourceHead, 64) ||
		receipt.PolicySerial == 0 || receipt.PolicySerial > 9007199254740991 || receipt.Sequence == 0 || receipt.Sequence > 9007199254740991 ||
		receipt.Resources == nil || len(receipt.Resources) > 4096 {
		return invalid("identity, source point or bounds are invalid")
	}
	if receipt.State != "applied" && receipt.State != "cleanup_pending" && receipt.State != "complete" {
		return invalid("state is invalid")
	}
	seen := map[string]map[uint64]bool{}
	pending := false
	for _, resource := range receipt.Resources {
		if !canonicalHex(resource.Session, 32) || !canonicalHex(resource.Revision, 64) || !canonicalHex(resource.EvidenceDigest, 64) ||
			resource.PolicySerial == 0 || resource.PolicySerial > receipt.PolicySerial || resource.ID == 0 || resource.ID > 9007199254740991 || resource.Kind < 1 || resource.Kind > 13 ||
			len(resource.Error) > 1024 || !utf8.ValidString(resource.Error) || strings.ContainsRune(resource.Error, 0) {
			return invalid("resource is invalid")
		}
		if seen[resource.Session] == nil {
			seen[resource.Session] = map[uint64]bool{}
		}
		if seen[resource.Session][resource.ID] {
			return invalid("resource identity is repeated")
		}
		seen[resource.Session][resource.ID] = true
		if resource.State != "verified" && resource.State != "pending" {
			return invalid("resource state is invalid")
		}
		if resource.State == "verified" && resource.Error != "" {
			return invalid("verified resource contains an error")
		}
		pending = pending || resource.State == "pending"
	}
	if receipt.State == "complete" && pending || receipt.State == "cleanup_pending" && !pending {
		return invalid("state contradicts its original resources")
	}
	encoded, err := json.Marshal(receipt)
	if err != nil {
		return nil, err
	}
	if len(encoded) > 1024*1024 {
		return invalid("payload is too large")
	}
	return encoded, nil
}

func ReceiptDigest(receipt Receipt) (string, error) {
	encoded, err := CanonicalReceipt(receipt)
	if err != nil {
		return "", err
	}
	digest := sha256.Sum256(encoded)
	return hex.EncodeToString(digest[:]), nil
}
