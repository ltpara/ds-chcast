package agent

import (
	"context"
	"crypto/ed25519"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"github.com/ltpara/ds-chcast/server/internal/controlrole"
	"github.com/ltpara/ds-chcast/server/internal/identity"
)

func TestControlRoleReceiptSpoolSignsRetriesAndConsumesOnlyAcknowledgedSnapshots(t *testing.T) {
	dir := t.TempDir()
	receipt := controlrole.Receipt{
		Version: 1, Subject: "alice", Revision: strings.Repeat("a", 64), PolicySerial: 7,
		RuntimeID: strings.Repeat("b", 32), Sequence: 11, SourceHead: strings.Repeat("c", 64),
		State: "cleanup_pending", Resources: []controlrole.ReceiptResource{{
			Session: strings.Repeat("d", 32), Revision: strings.Repeat("a", 64), PolicySerial: 7,
			ID: 65, Kind: 8, State: "pending", EvidenceDigest: strings.Repeat("e", 64),
		}},
	}
	canonical, err := controlrole.CanonicalReceipt(receipt)
	if err != nil {
		t.Fatal(err)
	}
	digest, err := controlrole.ReceiptDigest(receipt)
	if err != nil {
		t.Fatal(err)
	}
	path := filepath.Join(dir, digest+".json")
	if err := os.WriteFile(path, canonical, 0600); err != nil {
		t.Fatal(err)
	}
	priv := identity.PrivateKeyFromSecret("control-receipt-spool-device")
	expectedAck, keyFingerprint, err := controlrole.SignReceiptAcknowledgement(controlrole.ReceiptAcknowledgement{
		DeviceID: "device-1", PublicKey: priv.Public().(ed25519.PublicKey),
		Subject: receipt.Subject, Revision: receipt.Revision, PolicySerial: receipt.PolicySerial,
		RuntimeID: receipt.RuntimeID, Sequence: receipt.Sequence, SourceHead: receipt.SourceHead,
		State: receipt.State, Digest: digest, ReportedAtMS: 1765300000123, Current: true,
	}, priv)
	if err != nil {
		t.Fatal(err)
	}
	ackPath := filepath.Join(dir, digest+"."+keyFingerprint+".ack")
	var calls int
	acknowledge := 0
	server := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		calls++
		if r.Method != http.MethodPost || r.URL.Path != "/v1/hosts/device-1/control-role/receipt" {
			t.Errorf("unexpected request: %s %s", r.Method, r.URL.Path)
			w.WriteHeader(http.StatusNotFound)
			return
		}
		if r.Header.Get("Authorization") != "Bearer host-server-key" {
			t.Errorf("host API credential was not used")
		}
		var body struct {
			Receipt   controlrole.Receipt `json:"receipt"`
			Timestamp int64               `json:"timestamp"`
			Signature string              `json:"signature"`
		}
		if err := json.NewDecoder(r.Body).Decode(&body); err != nil {
			t.Errorf("decode request: %v", err)
			w.WriteHeader(http.StatusBadRequest)
			return
		}
		encoded, err := controlrole.CanonicalReceipt(body.Receipt)
		if err != nil || string(encoded) != string(canonical) || body.Timestamp <= 0 ||
			!identity.Verify(priv.Public().(ed25519.PublicKey), identity.HostControlRoleReceiptMessage("device-1", canonical, body.Timestamp), body.Signature) {
			t.Errorf("receipt signature or canonical payload is invalid: %v", err)
			w.WriteHeader(http.StatusUnauthorized)
			return
		}
		if acknowledge == 0 {
			w.WriteHeader(http.StatusServiceUnavailable)
			return
		}
		ack := map[string]any{
			"subject": receipt.Subject, "revision": receipt.Revision,
			"policy_serial": receipt.PolicySerial, "runtime_id": receipt.RuntimeID,
			"sequence": receipt.Sequence, "source_head": receipt.SourceHead,
			"state": receipt.State, "digest": digest,
			"reported_at_ms": int64(1765300000123), "current": true,
		}
		if acknowledge == 1 {
			ack["digest"] = strings.Repeat("0", 64)
		}
		w.Header().Set("Content-Type", "application/json")
		_ = json.NewEncoder(w).Encode(ack)
	}))
	defer server.Close()

	spool := &controlRoleReceiptSpool{
		dir: dir, hostID: "device-1", priv: priv,
		api: newAPIClient(server.URL, "host-server-key", nil, nil), log: quietLogger(),
	}
	spool.drain(context.Background())
	if calls != 1 {
		t.Fatalf("failed upload calls = %d, want 1", calls)
	}
	if _, err := os.Stat(path); err != nil {
		t.Fatalf("unacknowledged snapshot was consumed: %v", err)
	}

	acknowledge = 1
	spool.drain(context.Background())
	if calls != 2 {
		t.Fatalf("mismatched acknowledgment calls = %d, want 2", calls)
	}
	if _, err := os.Stat(path); err != nil {
		t.Fatalf("snapshot with mismatched acknowledgment was consumed: %v", err)
	}
	if _, err := os.Stat(ackPath); !os.IsNotExist(err) {
		t.Fatalf("mismatched acknowledgment created a native handoff: %v", err)
	}

	acknowledge = 2
	spool.drain(context.Background())
	if calls != 3 {
		t.Fatalf("retry calls = %d, want 3", calls)
	}
	if _, err := os.Stat(path); !os.IsNotExist(err) {
		t.Fatalf("acknowledged snapshot remains: %v", err)
	}
	if got, err := os.ReadFile(ackPath); err != nil || string(got) != string(expectedAck) {
		t.Fatalf("durable native acknowledgment handoff differs: len=%d err=%v", len(got), err)
	}

	// A lost local delete after a server commit is safe: the same immutable
	// snapshot can be replayed and the server's runtime/subject/sequence key is
	// idempotent.
	if err := os.WriteFile(path, canonical, 0600); err != nil {
		t.Fatal(err)
	}
	spool.drain(context.Background())
	if calls != 4 {
		t.Fatalf("idempotent replay calls = %d, want 4", calls)
	}
	if _, err := os.Stat(path); !os.IsNotExist(err) {
		t.Fatalf("replayed acknowledged snapshot remains: %v", err)
	}
	if got, err := os.ReadFile(ackPath); err != nil || string(got) != string(expectedAck) {
		t.Fatalf("idempotent retry changed native acknowledgment bytes: len=%d err=%v", len(got), err)
	}
}

func TestControlRoleReceiptSpoolPreservesInvalidEvidence(t *testing.T) {
	dir := t.TempDir()
	wrongName := filepath.Join(dir, strings.Repeat("0", 64)+".json")
	if err := os.WriteFile(wrongName, []byte(`{"version":1}`), 0600); err != nil {
		t.Fatal(err)
	}
	spool := &controlRoleReceiptSpool{dir: dir, hostID: "device-1", priv: identity.PrivateKeyFromSecret("receipt"),
		api: newAPIClient("http://127.0.0.1:1", "", nil, nil), log: quietLogger()}
	spool.drain(context.Background())
	if _, err := os.Stat(wrongName); err != nil {
		t.Fatalf("invalid snapshot was deleted instead of preserved: %v", err)
	}
}

func TestControlRoleReceiptSpoolRejectsNonCanonicalAndOversizedFiles(t *testing.T) {
	dir := t.TempDir()
	for _, name := range []string{strings.Repeat("1", 64) + ".json", strings.Repeat("2", 64) + ".json"} {
		path := filepath.Join(dir, name)
		contents := []byte(`{"version":1}`)
		if strings.HasPrefix(name, "2") {
			contents = []byte(strings.Repeat("x", maxControlRoleReceiptBytes+1))
		}
		if err := os.WriteFile(path, contents, 0600); err != nil {
			t.Fatal(err)
		}
	}
	spool := &controlRoleReceiptSpool{dir: dir, hostID: "device-1", priv: identity.PrivateKeyFromSecret("receipt"),
		api: newAPIClient("http://127.0.0.1:1", "", nil, nil), log: quietLogger()}
	spool.drain(context.Background())
	entries, err := os.ReadDir(dir)
	if err != nil || len(entries) != 2 {
		t.Fatalf("invalid snapshots were not retained: %d entries, %v", len(entries), err)
	}
	data, err := readControlRoleReceiptFile(filepath.Join(dir, entries[0].Name()))
	if err != nil {
		t.Fatalf("bounded non-canonical snapshot could not be read: %v", err)
	}
	var receipt controlrole.Receipt
	if json.Unmarshal(data, &receipt) != nil {
		t.Fatal("invalid snapshot unexpectedly decoded")
	}
	if _, err := controlrole.CanonicalReceipt(receipt); err == nil {
		t.Fatal("non-canonical snapshot passed receipt validation")
	}
	if _, err := readControlRoleReceiptFile(filepath.Join(dir, entries[1].Name())); err == nil {
		t.Fatal("oversized snapshot unexpectedly passed file bounds")
	}
}

func TestControlRoleReceiptNativeGoldenFixture(t *testing.T) {
	data, err := os.ReadFile("../../../tests/data/control_role_receipt_native.json")
	if err != nil {
		t.Fatal(err)
	}
	var receipt controlrole.Receipt
	if err := json.Unmarshal(data, &receipt); err != nil {
		t.Fatal(err)
	}
	canonical, err := controlrole.CanonicalReceipt(receipt)
	if err != nil {
		t.Fatal(err)
	}
	fixture := strings.TrimSuffix(string(data), "\n")
	fixture = strings.TrimSuffix(fixture, "\r")
	if fixture != string(canonical) {
		t.Fatal("native receipt serializer fixture differs from the signed Go canonical form")
	}
	digest, err := controlrole.ReceiptDigest(receipt)
	if err != nil || !validControlRoleReceiptFileName(digest+".json") {
		t.Fatalf("native receipt fixture digest is invalid: %q, %v", digest, err)
	}
}
