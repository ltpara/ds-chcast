package account

import (
	"errors"
	"strings"
	"testing"

	"github.com/ltpara/ds-chcast/server/internal/controlrole"
	"github.com/ltpara/ds-chcast/server/internal/pgtest"
)

func TestControlRoleReceiptPersistence(t *testing.T) {
	testControlRoleReceiptPersistence(t, controlRoleTestStore(t))
}

func TestPostgresControlRoleReceiptPersistence(t *testing.T) {
	store, err := OpenPostgres(pgtest.Schema(t))
	if err != nil {
		t.Fatal(err)
	}
	defer store.Close()
	testControlRoleReceiptPersistence(t, store)
}

func testControlRoleReceiptPersistence(t *testing.T, store *Store) {
	t.Helper()
	alice, err := store.CreateUser("alice", "correct horse")
	if err != nil {
		t.Fatal(err)
	}
	if _, err := store.SetDevicePolicy("eastbox", DevicePolicyOpen, 0, nil, nil, "root"); err != nil {
		t.Fatal(err)
	}
	role, err := store.CreateControlRole("role", "Role", "", "", controlrole.Settings{"input": controlrole.Disable})
	if err != nil {
		t.Fatal(err)
	}
	if _, err := store.BindControlRole(role.ID, alice.ID, "eastbox", role.Revision); err != nil {
		t.Fatal(err)
	}
	policy, err := store.ControlRoleHostPolicy("eastbox")
	if err != nil || len(policy.Scopes) != 1 {
		t.Fatalf("policy: %+v %v", policy, err)
	}
	receipt := controlrole.Receipt{Version: 1, Subject: alice.ID, Revision: policy.Scopes[0].Revision, PolicySerial: policy.Serial,
		RuntimeID: strings.Repeat("a", 32), Sequence: 2, SourceHead: strings.Repeat("b", 64), State: "complete", Resources: []controlrole.ReceiptResource{}}
	first, err := store.RecordControlRoleReceipt("eastbox", "device-key", receipt)
	if err != nil || !first.Current || !first.Changed || first.Digest == "" {
		t.Fatalf("first receipt: %+v %v", first, err)
	}
	duplicate, err := store.RecordControlRoleReceipt("eastbox", "device-key", receipt)
	if err != nil || duplicate.Changed || duplicate.Digest != first.Digest || duplicate.ReportedAtMS != first.ReportedAtMS {
		t.Fatalf("duplicate: %+v %v", duplicate, err)
	}
	changed := receipt
	changed.SourceHead = strings.Repeat("c", 64)
	if _, err := store.RecordControlRoleReceipt("eastbox", "device-key", changed); !errors.Is(err, ErrControlRoleReceiptConflict) {
		t.Fatalf("same sequence replaced its source: %v", err)
	}
	if _, err := store.RecordControlRoleReceipt("otherbox", "device-key", receipt); !errors.Is(err, ErrControlRoleReceiptConflict) {
		t.Fatalf("cross-host receipt: %v", err)
	}
	changed = receipt
	changed.Subject = "another-account"
	if _, err := store.RecordControlRoleReceipt("eastbox", "device-key", changed); !errors.Is(err, ErrControlRoleReceiptConflict) {
		t.Fatalf("cross-account receipt: %v", err)
	}
	changed = receipt
	changed.PolicySerial++
	if _, err := store.RecordControlRoleReceipt("eastbox", "device-key", changed); !errors.Is(err, ErrControlRoleReceiptConflict) {
		t.Fatalf("future receipt: %v", err)
	}
	if _, err := store.UpdateControlRole(role.ID, role.Name, "", "", controlrole.Settings{"audio": controlrole.Disable}, role.Revision); err != nil {
		t.Fatal(err)
	}
	late, err := store.RecordControlRoleReceipt("eastbox", "device-key", receipt)
	if err != nil || late.Current || late.Changed {
		t.Fatalf("old complete receipt became current after a role change: %+v %v", late, err)
	}
	policy, err = store.ControlRoleHostPolicy("eastbox")
	if err != nil {
		t.Fatal(err)
	}
	receipt.PolicySerial = policy.Serial
	receipt.Revision = policy.Scopes[0].Revision
	receipt.Sequence++
	receipt.State = "cleanup_pending"
	receipt.Resources = []controlrole.ReceiptResource{{Session: strings.Repeat("d", 32), Revision: first.Revision,
		PolicySerial: first.PolicySerial, ID: 65, Kind: 8, State: "pending", EvidenceDigest: strings.Repeat("e", 64)}}
	pending, err := store.RecordControlRoleReceipt("eastbox", "device-key", receipt)
	if err != nil || !pending.Current || !pending.Changed || pending.State != "cleanup_pending" {
		t.Fatalf("current pending receipt: %+v %v", pending, err)
	}
}
